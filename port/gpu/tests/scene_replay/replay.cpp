// SPDX-License-Identifier: GPL-2.0-or-later
// The spotlight shadow of every captured frame, made again without the game: the capture's memory at its own addresses -> the same readers -> facts -> scene ->
// plan -> commands -> picture on this machine's device. Each step is held against what the running game had. A read of memory the capture lacks ends the frame
// with the address; nothing is made up. Output: one line per check that says something, then totals; two runs print the same.
//   replay DATASET [--cpu] [--frames A-B] [--json FILE] [--pairing] [--explain FRAME] [--late FRAME]
#include <cmath>
#include <set>
#include "dataset.h"
#include "common/headless.h"
#include "native/native_skin_cpu.h"
#include "render_core/image_diff.h"
#include "scene_replay/guest.h"
#include "shadow_live/facts_text.h"
#include "shadow_live/gpu.h"
#include "shadow_live/offline.h"
#include "shadow_live/reader.h"

using namespace shadow;
using namespace shadow::live;
using dataset::json;
namespace {
constexpr u32 N = Gpu::Size;
struct Totals {
    std::map<std::string, std::array<u64, 2>> n; ///< check -> held, failed
    bool Check(const std::string& what, bool ok, const std::string& detail = {}) {
        ++n[what][ok ? 0 : 1];
        if (!ok) std::printf("FAIL %s%s%s\n", what.c_str(), detail.empty() ? "" : ": ", detail.c_str());
        return ok;
    }
    [[nodiscard]] u64 Failed() const {
        u64 f = 0;
        for (const auto& [k, v] : n) f += v[1];
        return f;
    }
} g_totals;
std::string At(const dataset::Frame& f) { return "frame " + std::to_string(f.Number()); }
std::string Hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

// ----- what the device had: pieces on this device, each once
class Device {
public:
    headless::Device d;
    Gpu ours;
    u64 uploaded{}, reused{};
    void Open(headless::Pick pick) {
        d.Open(pick, true);
        if (const char* why = ours.Make({d.device, d.vma, true, 2}); why != nullptr) std::printf("FAIL device objects: %s\n", why), std::exit(1);
        slot_ = d.MakeImage({.imageType = vk::ImageType::e2D, .format = vk::Format::eD32Sfloat, .extent = {N, N, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
                             .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eDepthStencilAttachment});
        d.Run([&](vk::CommandBuffer cb) { // (Gpu::Record copies a slot first; here there is none, the game's picture is a piece)
            headless::Device::ToGeneral(cb, slot_, {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1});
            cb.clearDepthStencilImage(slot_, vk::ImageLayout::eGeneral, vk::ClearDepthStencilValue{1.f, 0}, vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1});
            headless::Device::Everything(cb);
        });
    }
    BufferBinding Buffer(const dataset::Set& set, const replay::Name& n, const std::function<void(std::vector<u8>&)>& change = {}) {
        if (!change) if (const auto it = buffers_.find(n); it != buffers_.end()) return ++reused, it->second;
        auto bytes = set.Bytes(n);
        if (change) change(bytes);
        const VkBufferCreateInfo ci = vk::BufferCreateInfo{.size = std::max<u64>(bytes.size(), 16), .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eIndirectBuffer};
        VmaAllocationCreateInfo a{};
        a.usage = VMA_MEMORY_USAGE_AUTO, a.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, a.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkBuffer b{};
        VmaAllocation kept{};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(d.vma, &ci, &a, &b, &kept, &info) != VK_SUCCESS) std::puts("FAIL no memory for a buffer"), std::exit(1);
        std::memcpy(info.pMappedData, bytes.data(), bytes.size());
        uploaded += bytes.size();
        const BufferBinding x{vk::Buffer{b}, 0, bytes.size()};
        if (!change) buffers_[n] = x;
        return x;
    }
    std::optional<ImageBinding> Texture(const dataset::Set& set, const dataset::TextureCopy& t) {
        if (!t.piece.valid() || t.format == 0) return std::nullopt;
        const auto key = std::make_tuple(t.piece, t.view_format, t.channels);
        if (const auto it = images_.find(key); it != images_.end()) return ++reused, it->second;
        const auto bytes = set.Bytes(t.piece);
        render::gpu::HostBuffer host;
        if (!host.Make(d.vma, bytes.size(), render::gpu::HostBuffer::For::Writing)) std::puts("FAIL no memory for a texture"), std::exit(1);
        std::memcpy(host.As<u8>(), bytes.data(), bytes.size());
        const vk::ImageSubresourceRange all{vk::ImageAspectFlagBits::eColor, 0, t.mips, 0, t.layers};
        const vk::Image image = d.MakeImage({.flags = t.view_format != t.format ? vk::ImageCreateFlagBits::eMutableFormat : vk::ImageCreateFlags{}, .imageType = vk::ImageType::e2D, .format = static_cast<vk::Format>(t.format),
                                             .extent = {t.width, t.height, 1}, .mipLevels = t.mips, .arrayLayers = t.layers, .samples = vk::SampleCountFlagBits::e1, .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst});
        std::vector<vk::BufferImageCopy> parts;
        for (const json& p : t.parts) parts.push_back({.bufferOffset = p[0], .imageSubresource = {vk::ImageAspectFlagBits::eColor, p[1], p[2], 1}, .imageExtent = {p[3], p[4], 1}});
        d.Run([&](vk::CommandBuffer cb) {
            headless::Device::ToGeneral(cb, image, all);
            cb.copyBufferToImage(host.Handle(), image, vk::ImageLayout::eGeneral, parts);
            headless::Device::Everything(cb);
        });
        const auto c = [](u32 v) { return static_cast<vk::ComponentSwizzle>(v); };
        const vk::ImageView view = headless::Vk(d.device.createImageView({.image = image, .viewType = vk::ImageViewType::e2D, .format = static_cast<vk::Format>(t.view_format),
                                                                          .components = {c(t.channels[0]), c(t.channels[1]), c(t.channels[2]), c(t.channels[3])}, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, t.mips, 0, 1}}));
        uploaded += bytes.size();
        return images_[key] = {image, view, vk::ImageLayout::eGeneral};
    }
    vk::Sampler Sampler(const json& s) {
        auto& made = samplers_[s.dump()];
        if (!made) {
            made = headless::Vk(d.device.createSampler({.magFilter = s[0], .minFilter = s[1], .mipmapMode = s[2], .addressModeU = s[3], .addressModeV = s[4], .addressModeW = s[5], .mipLodBias = s[6],
                                                        .anisotropyEnable = s[7].get<bool>(), .maxAnisotropy = s[8], .minLod = s[9], .maxLod = s[10]}));
        }
        return made;
    }
    /// A finished unit's picture. Empty with `why`: a resource it names is not in the capture
    std::vector<float> Draw(const dataset::Set& set, const dataset::Frame& f, const OfflineView& plan, const shadow::live::Scene& scene, std::string& why, const std::optional<std::pair<Key, std::function<void(std::vector<u8>&)>>>& change = {}) {
        std::map<Key, BufferBinding> buffers;
        std::map<Key, ImageBinding> images;
        for (const Use& u : plan.schedule->uses) {
            if (u.stage == Stage::DepthTarget) continue;
            if (u.stage == Stage::Pixel) {
                const auto t = f.textures.find(scene.textures.at(u.resource));
                const auto b = t != f.textures.end() ? Texture(set, t->second) : std::nullopt;
                if (!b) return why = "texture " + Hex(scene.textures.at(u.resource)) + " is not in the capture", std::vector<float>{};
                images[u.resource] = *b;
                continue;
            }
            const BufferFact& b = scene.buffers.at(u.resource);
            const auto c = f.buffers.find({b.address, b.bytes});
            if (c == f.buffers.end() || !c->second.piece.valid()) return why = "buffer " + Hex(b.address) + " is not in the capture", std::vector<float>{};
            buffers[u.resource] = Buffer(set, c->second.piece, change && change->first == u.resource ? change->second : std::function<void(std::vector<u8>&)>{});
        }
        for (const Packet& p : plan.schedule->pass.packets) ours.MakePipeline(KeyOf(PipelineOf(plan.schedule->pass, p)));
        const Bindings b{.buffer = [&](const Key& k) { const auto it = buffers.find(k); return it != buffers.end() ? std::optional{it->second} : std::nullopt; },
                         .image = [&](const Key& k) -> std::optional<ImageBinding> {
                             if (k == scene.atlas) return ours.Target();
                             const auto it = images.find(k);
                             return it != images.end() ? std::optional{it->second} : std::nullopt;
                         },
                         .sampler = [&](u32) { return f.line.contains("sampler") ? Sampler(f.line["sampler"]) : vk::Sampler{}; },
                         .pipeline = [&](const PipelineKey& k) { return ours.Find(k); },
                         .layout = ours.Layout(),
                         .storage_alignment = d.gpu.getProperties().limits.minStorageBufferOffsetAlignment};
        if (!Resolves(*plan.schedule, b, why)) return {};
        const std::array<std::span<const Command>, 1> unit{plan.commands};
        d.Run([&](vk::CommandBuffer cb) { ours.Record(cb, {slot_, 0, 0}, unit, b); });
        const auto out = ours.Read(1);
        return {out.begin(), out.end()};
    }

private:
    vk::Image slot_;
    std::map<replay::Name, BufferBinding> buffers_;
    std::map<std::tuple<replay::Name, u32, std::array<u32, 4>>, ImageBinding> images_;
    std::map<std::string, vk::Sampler> samplers_;
};

// ----- the moments again: only the pages the capture has are readable
struct Read { ViewFacts facts; std::vector<u64> selection; std::optional<u64> missing; };
Read ReadFrame(const dataset::Set& set, const dataset::Frame& f, replay::Mapped& memory, bool drop_a_page = false) {
    Read r;
    r.facts.frame = f.Number() + 1;
    const u64 scene = f.line["scene"], view = f.line["view"], frame_view = f.line["frame_view"], pass_block = f.line["pass_block"];
    const auto moment = [&](const char* name, const std::function<void()>& fn) {
        if (r.missing) return;
        auto runs = set.Moment(f, name);
        if (drop_a_page) runs.erase(runs.begin() + static_cast<std::ptrdiff_t>(runs.size() / 2));
        memory.Clear();
        if (const std::string why = memory.Put(runs, set.pieces); !why.empty()) std::printf("FAIL %s: %s\n", name, why.c_str()), std::exit(1);
        r.missing = memory.Guarded(fn);
    };
    moment("cull", [&] { Core::ShadowLive::ReadAtCull(scene, view, r.facts, r.selection); });
    moment("batches", [&] { (void)Core::ShadowLive::ReadAtBatches(frame_view, r.facts); });
    moment("pass", [&] { Core::ShadowLive::ReadAtPass(pass_block, f.line["view_type"], r.facts); });
    r.facts.sampler = f.line.contains("sampler") ? 1 : 0;
    return r;
}

/// A plan by the game's names: the same whichever way its scene was made
std::string PlanText(const ViewFacts& v, const shadow::live::Scene& s, const Pass& pass) {
    json all = json::array();
    const auto buffer = [&](const Key& k) { return k.valid() ? json::array({s.buffers.at(k).address, s.buffers.at(k).bytes}) : json(); };
    for (const Packet& p : pass.packets) {
        const ObjectFact& o = v.objects[s.ObjectOf(p.instance)];
        std::array<u32, 16> m{};
        std::memcpy(m.data(), p.clip_from_object.data(), sizeof m);
        std::array<float, 4> uv = p.alpha_test.uv_transform;
        all.push_back({o.id, o.sections[p.section].id, o.sections[p.section].material, static_cast<u32>(p.variant), p.raster, p.first_index, p.index_count, p.base_vertex, buffer(p.index_buffer), buffer(p.vertex_buffer), p.vertex_stride, p.position_offset,
                       static_cast<u32>(p.source), p.instances, buffer(p.records), buffer(p.list), buffer(p.args), p.args_offset, p.uv_offset, buffer(p.uv1_buffer), buffer(p.packed_ids), buffer(p.packed_matrices), buffer(p.blend_weights), buffer(p.cell_ids),
                       buffer(p.cell_table), p.alpha_texture.valid() ? json(s.textures.at(p.alpha_texture)) : json(), uv, p.alpha_test.reference, p.alpha_test.floor, p.alpha_test.dither, p.alpha_test.cells, m, p.posed});
    }
    std::sort(all.begin(), all.end()); // (casters at equal distances are ordered by our keys, which the two scenes give out differently)
    return all.dump();
}

/// Which frame's facts do a frame's draws belong to? Matrices of the same object and section that differ, for its neighbours' draws too (a capture that paired a
/// view with another frame's pass shows here: the moving objects fit another column)
void Pairing(const dataset::Set& set, replay::Mapped& memory) {
    std::puts("matrices that differ between a frame's plan (row) and the draws recorded with frame n-2 .. n+2; draws not in the plan");
    for (std::size_t i = 0; i < set.frames.size(); ++i) {
        const Read r = ReadFrame(set, set.frames[i], memory);
        OfflineView plan;
        if (r.missing || !plan.Make(r.facts).empty()) { std::printf("%s: no plan\n", At(set.frames[i]).c_str()); continue; }
        std::map<std::pair<u64, u64>, const Packet*> by;
        for (const Packet& p : plan.schedule->pass.packets) {
            const ObjectFact& o = r.facts.objects[plan.scene->ObjectOf(p.instance)];
            by[{o.id, o.sections[p.section].id}] = &p;
        }
        std::printf("%s:", At(set.frames[i]).c_str());
        for (int k = -2; k <= 2; ++k) {
            const auto it = std::find_if(set.frames.begin(), set.frames.end(), [&](const auto& f) { return f.Number() + 2 == set.frames[i].Number() + static_cast<u64>(k + 2); });
            if (it == set.frames.end()) { std::printf("       -  "); continue; }
            u64 differ = 0, lost = 0;
            for (const json& d : json::parse(set.Text(*it, "game_draws"))) {
                const auto p = by.find({d[0], d[1]});
                if (p == by.end()) { ++lost; continue; }
                const std::array<u32, 16> m = d[8];
                bool equal = true;
                for (std::size_t row = 0; row < 4; ++row) for (std::size_t col = 0; col < 4; ++col) equal = equal && std::memcmp(&p->second->clip_from_object[4 * row + col], &m[4 * col + row], 4) == 0;
                differ += !equal;
            }
            std::printf("  %4llu/%-3llu", static_cast<unsigned long long>(differ), static_cast<unsigned long long>(lost));
        }
        std::puts("");
    }
}

u64 Near(const std::vector<float>& a, std::span<const float> b) {
    u64 n = 0;
    for (std::size_t i = 0; i < a.size(); ++i) n += std::fabs(a[i] - b[i]) <= 0.001f;
    return n;
}

/// The whole memory as it stood at the last frame's cull: is it good for readers nobody has written yet? The cull's reader over it must find what it found over its
/// own pages; then everything the scene lists is walked: all categories, all views.
void Whole(const dataset::Set& set, const dataset::Frame& f, replay::Mapped& memory, const std::set<std::pair<u64, u64>>& have) {
    using Core::NativeGuest::R;
    const u64 scene = f.line["scene"], view = f.line["view"];
    ViewFacts own, whole;
    std::vector<u64> a, b;
    const auto put = [&](const std::vector<replay::Run>& runs) { if (const std::string why = memory.Put(runs, set.pieces); !why.empty()) std::printf("FAIL the whole memory: %s\n", why.c_str()), std::exit(1); };
    memory.Clear(), put(set.Moment(f, "cull"));
    const auto m1 = memory.Guarded([&] { Core::ShadowLive::ReadAtCull(scene, view, own, a); });
    memory.Clear();
    put(set.Runs(set.about["base"]["runs"]));
    for (const auto& [n, runs] : set.memory) if (n <= f.Number()) put(set.Runs(runs));
    const auto m2 = memory.Guarded([&] { Core::ShadowLive::ReadAtCull(scene, view, whole, b); });
    g_totals.Check("the whole memory holds what the cull's reader needs", !m1 && !m2, "lacks " + Hex(m2.value_or(0)));
    const std::string x = FactsText(own), y = FactsText(whole);
    u64 lines = 0, other = 0;
    for (std::size_t i = 0, j = 0; i < x.size() && j < y.size(); ++lines) {
        const std::size_t e = x.find('\n', i), g = y.find('\n', j);
        other += x.compare(i, e - i, y, j, g - j) != 0;
        i = e + 1, j = g + 1;
    }
    std::printf("whole memory at frame %llu: %zu pages; the cull's facts read from it: %llu of %llu lines are other ones than over the reader's own pages, selection %s\n", static_cast<unsigned long long>(f.Number()), memory.Pages(), static_cast<unsigned long long>(other), static_cast<unsigned long long>(lines), a == b ? "the same" : "another");
    u64 all = 0, unread = 0;
    for (u64 c = 0; c < 13; ++c) {
        u64 n = 0, bad = 0, sections = 0, triangles = 0, buffers = 0, there = 0, posed = 0;
        std::vector<u64> objects;
        if (memory.Guarded([&] { n = R<u32>(scene + 0x90 + 0x18 * c); for (u64 i = 0; i < n; ++i) objects.push_back(R<u64>(R<u64>(scene + 0x88 + 0x18 * c) + 8 * i)); })) { std::printf("  category %llu: its list is not in the set\n", static_cast<unsigned long long>(c)), ++unread; continue; }
        if (n == 0) continue;
        for (const u64 o : objects) {
            ObjectFact x1;
            ModelFact m;
            if (memory.Guarded([&] { x1 = Core::ShadowLive::ReadObject(o), m = Core::ShadowLive::ReadModel(x1.model); })) { ++bad; continue; }
            for (const SectionFact& s : x1.sections) ++sections, triangles += s.triangles;
            posed += x1.skin_ready;
            if (m.vertices.address != 0) ++buffers, there += have.contains({m.vertices.address, m.vertices.bytes}) && have.contains({m.indices.address, m.indices.bytes});
        }
        all += n, unread += bad;
        std::printf("  category %llu: %llu objects, %llu not readable, %llu sections, %llu triangles, %llu posed; vertex and index buffers: %llu named, %llu of them in the set as the device had them\n", static_cast<unsigned long long>(c), static_cast<unsigned long long>(n),
                    static_cast<unsigned long long>(bad), static_cast<unsigned long long>(sections), static_cast<unsigned long long>(triangles), static_cast<unsigned long long>(posed), static_cast<unsigned long long>(buffers), static_cast<unsigned long long>(there));
    }
    for (const auto& [what, head] : {std::pair{"light", 0x1bb38}, std::pair{"camera", 0x1bb28}}) {
        u64 n = 0, casters = 0;
        const auto bad = memory.Guarded([&] { for (u64 w = R<u64>(scene + static_cast<u64>(head)); w != 0 && n < 64; w = R<u64>(w)) ++n, casters += R<u32>(w + 0x1b8); });
        unread += bad.has_value();
        std::printf("  %s views: %llu%s, objects in their first lists: %llu\n", what, static_cast<unsigned long long>(n), bad ? " (then a page that is not in the set)" : "", static_cast<unsigned long long>(casters));
    }
    g_totals.Check("every object and view the scene lists is readable", unread == 0 && all != 0, std::to_string(unread) + " are not");
}

using Change = std::optional<std::pair<Key, std::function<void(std::vector<u8>&)>>>;
/// The game's pass reads a material's values when it draws, and they may be replaced under it: its picture then mixes this frame's version (its first draws) with
/// the next one's (the rest). Ours takes the published version for all (owner's decision). `left` 0 and `in_order`: the picture is exactly such a mix.
struct Mixed { u64 left{~0ull}, late{}, tried{}; bool in_order{}; };
Mixed MixedVersions(const dataset::Set& set, const dataset::Frame& f, const ViewFacts& now, const ViewFacts& next, std::span<const float> game, Device& device, const Change& change = {}, bool say = false) {
    Mixed out;
    OfflineView a, b;
    ViewFacts v = now; // (the next frame's values and nothing else of it)
    for (auto& [id, m] : v.materials) if (const auto it = next.materials.find(id); it != next.materials.end() && m.constants && it->second.constants) m.constants = it->second.constants;
    if (!a.Make(now).empty() || !b.Make(v).empty() || a.schedule->pass.packets.size() != b.schedule->pass.packets.size()) return out;
    std::map<std::pair<u64, u64>, std::size_t> order; // the game's draws: object, primitive -> when
    for (const json& d : json::parse(set.Text(f, "game_draws"))) order.emplace(std::pair<u64, u64>{d[0], d[1]}, order.size());
    std::string why;
    const auto left = [&](const OfflineView& x) {
        const auto p = device.Draw(set, f, x, *a.scene, why, change);
        return p.empty() ? ~0ull : CompareDepth(p, game, N, 1.f).differing;
    };
    out.left = left(a);
    Pass mixed = a.schedule->pass;
    std::map<u64, std::array<std::size_t, 2>> edge; // material -> its last draw with this frame's values, its first with the next one's
    for (std::size_t i = 0; i < mixed.packets.size(); ++i) {
        const AlphaTest& other = b.schedule->pass.packets[i].alpha_test;
        if (mixed.packets[i].alpha_test == other) continue;
        Pass t = mixed;
        t.packets[i].alpha_test = other;
        OfflineView x;
        if (!x.Finish(Pass{t}, *a.scene).empty()) continue;
        ++out.tried;
        const u64 n = left(x);
        const ObjectFact& o = now.objects[a.scene->ObjectOf(mixed.packets[i].instance)];
        const SectionFact& sec = o.sections[mixed.packets[i].section];
        if (say && n != out.left) std::printf("    draw %zu (object %s section %u) with the other version: %llu -> %llu\n", i, Hex(o.id).c_str(), mixed.packets[i].section, static_cast<unsigned long long>(out.left), static_cast<unsigned long long>(n));
        if (n == out.left) continue; // (it shows no difference: either version)
        const auto w = order.find({o.id, sec.id});
        auto& e = edge.try_emplace(sec.material, std::array<std::size_t, 2>{0, ~std::size_t{0}}).first->second;
        const std::size_t when = w != order.end() ? w->second + 1 : 0;
        if (n < out.left) out.left = n, mixed = std::move(t), ++out.late, e[1] = std::min(e[1], when);
        else e[0] = std::max(e[0], when);
    }
    out.in_order = out.late != 0 && std::all_of(edge.begin(), edge.end(), [](const auto& e) { return e.second[0] < e.second[1]; });
    return out;
}
/// A picture that is not the game's: which packets, each drawn alone, own the differing texels, here and in the game
void Explain(const dataset::Set& set, const dataset::Frame& f, replay::Mapped& memory, Device& device) {
    const Read r = ReadFrame(set, f, memory);
    OfflineView whole;
    std::string why;
    if (r.missing || !(why = whole.Make(r.facts)).empty()) return void(std::printf("%s: no plan %s\n", At(f).c_str(), why.c_str()));
    const auto ours = device.Draw(set, f, whole, *whole.scene, why);
    const auto bytes = set.Bytes(dataset::Set::Of(f.line["reference"]["piece"]));
    const std::span<const float> game{reinterpret_cast<const float*>(bytes.data()), bytes.size() / 4};
    std::vector<std::size_t> at;
    for (std::size_t i = 0; i < ours.size(); ++i) if (std::memcmp(&ours[i], &game[i], 4) != 0) at.push_back(i);
    const DepthDiff d = CompareDepth(ours, game, N, 1.f);
    std::printf("%s: %zu texels differ, %llu where ours is closer to the light; box %u,%u .. %u,%u\n", At(f).c_str(), at.size(), static_cast<unsigned long long>(d.closer), d.x0, d.y0, d.x1, d.y1);
    for (const dataset::Frame& g : set.frames) { // the same view with a neighbour's material values, and nothing else of it
        if (g.Number() == f.Number() || g.Number() + 2 < f.Number() || g.Number() > f.Number() + 2) continue;
        const Read other = ReadFrame(set, g, memory);
        ViewFacts v = r.facts;
        u64 changed = 0;
        std::string which;
        for (auto& [id, m] : v.materials) {
            const auto it = other.facts.materials.find(id);
            if (it == other.facts.materials.end() || !m.constants || !it->second.constants || std::memcmp(&*m.constants, &*it->second.constants, sizeof *m.constants) == 0) continue;
            const std::uint32_t program = m.own_vertex_program;
            m = it->second, m.own_vertex_program = program, ++changed;
            if (which.size() < 200) which += " " + Hex(id);
        }
        OfflineView w;
        if (!(why = w.Make(v)).empty()) continue;
        const auto with = device.Draw(set, f, w, *w.scene, why);
        std::printf("  with the values of frame %llu in %llu materials (%s ): %llu texels differ\n", static_cast<unsigned long long>(g.Number()), static_cast<unsigned long long>(changed), which.c_str(), static_cast<unsigned long long>(CompareDepth(with, game, N, 1.f).differing));
        // one by one: a material whose neighbour value brings the picture nearer keeps it
        if (g.Number() == f.Number() + 1 || g.Number() + 1 == f.Number()) {
            ViewFacts best = r.facts;
            u64 least = at.size();
            std::string taken;
            for (const auto& [id, m] : v.materials) {
                if (!m.constants || std::memcmp(&*m.constants, &*best.materials[id].constants, sizeof *m.constants) == 0) continue;
                ViewFacts t = best;
                t.materials[id] = m;
                OfflineView x;
                if (!x.Make(t).empty()) continue;
                const u64 n = CompareDepth(device.Draw(set, f, x, *x.scene, why), game, N, 1.f).differing;
                if (n != least) std::printf("    %s alone: %llu -> %llu\n", Hex(id).c_str(), static_cast<unsigned long long>(least), static_cast<unsigned long long>(n));
                if (n < least) least = n, best = std::move(t), taken += " " + Hex(id);
            }
            const Mixed m = MixedVersions(set, f, r.facts, v, game, device, {}, true);
            std::printf("  draw by draw: %llu texels differ, with %llu of %llu draws from frame %llu's values, %s\n", static_cast<unsigned long long>(m.left), static_cast<unsigned long long>(m.late), static_cast<unsigned long long>(m.tried), static_cast<unsigned long long>(g.Number()),
                        m.in_order ? "the game's later ones" : "not one switch in the game's order");
            std::printf("  the best of both frames: %llu texels differ, with the values of frame %llu in%s\n", static_cast<unsigned long long>(least), static_cast<unsigned long long>(g.Number()), taken.empty() ? " no material" : taken.c_str());
        }
    }
    std::vector<bool> here(at.size()), there(at.size());
    const Pass all = whole.schedule->pass;
    for (const Packet& p : all.packets) {
        Pass one = all;
        one.packets = {p};
        OfflineView v;
        if (!(why = v.Finish(std::move(one), *whole.scene)).empty()) { std::printf("  a packet alone: %s\n", why.c_str()); continue; }
        const auto alone = device.Draw(set, f, v, *whole.scene, why);
        u64 mine = 0, theirs = 0, covers = 0;
        for (std::size_t i = 0; i < at.size(); ++i) {
            covers += alone[at[i]] != 1.f;
            if (std::memcmp(&alone[at[i]], &ours[at[i]], 4) == 0) ++mine, here[i] = true;
            if (std::memcmp(&alone[at[i]], &game[at[i]], 4) == 0) ++theirs, there[i] = true;
        }
        if (mine + theirs < 64) continue;
        const ObjectFact& o = r.facts.objects[whole.scene->ObjectOf(p.instance)];
        std::printf("  object %s section %u: variant %u, %u indices, material %s, %s: owns %llu here, %llu in the game, covers %llu\n", Hex(o.id).c_str(), p.section, static_cast<u32>(p.variant), p.index_count, Hex(o.sections[p.section].material).c_str(), p.posed ? "posed" : "rigid",
                    static_cast<unsigned long long>(mine), static_cast<unsigned long long>(theirs), static_cast<unsigned long long>(covers));
    }
    std::printf("  of the differing texels %lld are some packet's here, %lld are some packet's in the game\n", static_cast<long long>(std::count(here.begin(), here.end(), true)), static_cast<long long>(std::count(there.begin(), there.end(), true)));
}

/// What one input taken from the next frame does to this frame's picture: one line per animated material and per posed buffer (to recognise a difference seen live)
void Late(const dataset::Set& set, const dataset::Frame& f, const dataset::Frame& g, replay::Mapped& memory, Device& device) {
    const Read r = ReadFrame(set, f, memory), next = ReadFrame(set, g, memory);
    OfflineView whole;
    std::string why;
    if (r.missing || next.missing || !(why = whole.Make(r.facts)).empty()) return void(std::printf("%s: no plan %s\n", At(f).c_str(), why.c_str()));
    const auto ours = device.Draw(set, f, whole, *whole.scene, why);
    const auto say = [&](const std::string& what, const std::vector<float>& p) {
        if (p.empty()) return void(std::printf("  %s: %s\n", what.c_str(), why.c_str()));
        const DepthDiff d = CompareDepth(p, ours, N, 1.f);
        if (d.differing != 0) std::printf("  %s: %llu texels, box %u,%u .. %u,%u, largest %.5f, only one of them drawn: %llu\n", what.c_str(), static_cast<unsigned long long>(d.differing), d.x0, d.y0, d.x1, d.y1, static_cast<double>(d.max_abs), static_cast<unsigned long long>(d.only_ours + d.only_theirs));
    };
    std::printf("%s with one input of frame %llu at a time\n", At(f).c_str(), static_cast<unsigned long long>(g.Number()));
    for (const auto& [id, m] : r.facts.materials) {
        const auto it = next.facts.materials.find(id);
        if (it == next.facts.materials.end() || !m.constants || !it->second.constants || std::memcmp(&*m.constants, &*it->second.constants, sizeof *m.constants) == 0) continue;
        ViewFacts v = r.facts;
        v.materials[id].constants = it->second.constants;
        OfflineView x;
        if (x.Make(v).empty()) say("material " + Hex(id), device.Draw(set, f, x, *x.scene, why));
    }
    std::set<Key> tried;
    for (const Packet& p : whole.schedule->pass.packets) {
        if (!p.posed || !tried.insert(p.vertex_buffer).second) continue;
        const BufferFact& b = whole.scene->buffers.at(p.vertex_buffer);
        const auto a = f.buffers.find({b.address, b.bytes}), c = g.buffers.find({b.address, b.bytes});
        if (a == f.buffers.end() || c == g.buffers.end() || a->second.piece == c->second.piece) continue;
        say("pose of " + Hex(r.facts.objects[whole.scene->ObjectOf(p.instance)].id), device.Draw(set, f, whole, *whole.scene, why, Change{std::pair{p.vertex_buffer, std::function<void(std::vector<u8>&)>{[&](std::vector<u8>& to) { to = set.Bytes(c->second.piece); }}}}));
    }
}

struct Coverage {
    std::set<u64> objects, cast, buffers_there;
    std::map<std::string, std::set<u64>> blocked; ///< why -> objects
    std::map<u32, u64> variants;
} g_coverage;
/// Every object of the category as if the light reached all of them: which the planner takes, and why not the others
void Cover(const ViewFacts& v, const shadow::live::Scene& scene, const Selection& base, const std::set<std::pair<u64, u64>>& have) {
    Selection all = base;
    all.casters.clear(), all.d2.clear();
    scene.snap.ForEach<InstanceRec>([&](Key k, const InstanceRec&) { all.casters.push_back(k), all.d2.push_back(0); });
    const auto a = AuditView(scene.snap, all, scene.target);
    if (!ok(a)) {
        g_coverage.blocked[std::string{"the whole view: "} + std::get<Refusal>(a).detail].insert(0);
        return;
    }
    for (const Packet& p : std::get<Audit>(a).planned) ++g_coverage.variants[static_cast<u32>(p.variant)];
    for (const Refusal& r : std::get<Audit>(a).blockers) g_coverage.blocked[std::string{CodeName(r.code)} + ": " + r.detail].insert(r.subject.kind == InstanceRec::RecordKind && scene.objects.contains(r.subject.index) ? v.objects[scene.ObjectOf(r.subject)].id : 0);
    for (const ObjectFact& o : v.objects) {
        g_coverage.objects.insert(o.id);
        if (const auto m = v.models.find(o.model); m != v.models.end() && have.contains({m->second.vertices.address, m->second.vertices.bytes}) && have.contains({m->second.indices.address, m->second.indices.bytes})) g_coverage.buffers_there.insert(o.id);
    }
}

// ----- skinning: the poses made again from bind pose, weights and bones
void Skinning(const dataset::Set& set) {
    u64 made = 0, vertices = 0, differ = 0, other = 0, unread = 0;
    std::map<std::string, u64> by;
    std::map<u64, std::vector<float>> steps;
    for (const dataset::Dispatch& d : set.dispatches) {
        ++by[d.program];
        std::vector<std::vector<u8>> bytes;
        for (const auto& b : d.bindings) bytes.push_back(b.piece.valid() ? set.Bytes(b.piece) : std::vector<u8>{});
        const auto words = [&](std::size_t i) { return i < bytes.size() && !bytes[i].empty() ? reinterpret_cast<const u32*>(bytes[i].data()) : nullptr; };
        const auto count = [&](std::size_t i) { return i < bytes.size() ? bytes[i].size() / 4 : 0; };
        std::size_t out = 0;
        if (std::stoull(d.program, nullptr, 16) == Core::NativeSkinCpu::ShaderHash && bytes.size() >= 6) {
            out = 4;
            Core::NativeSkinCpu::ShadowDispatch({words(0), count(0), words(1), count(1), words(2), count(2), words(3), count(3), d.bindings[4].address, count(4), d.bindings[5].address, count(5), d.groups[0]});
        } else if (std::stoull(d.program, nullptr, 16) == Core::NativeSkinCpu::ShaderHashWide && bytes.size() >= 13) {
            out = 6;
            Core::NativeSkinCpu::WideBuffers w;
            for (std::size_t i = 0; i < 13; ++i) w.p[i] = words(i), w.n[i] = count(i);
            w.out_a = d.bindings[6].address, w.out_a_dwords = count(6), w.out_b = d.bindings[7].address, w.out_b_dwords = count(7), w.groups_x = d.groups[0];
            Core::NativeSkinCpu::ShadowDispatchWide(w);
        } else {
            ++other;
            continue;
        }
        const u32* mine = d.bindings[out].written ? Core::NativeSkinCpu::Lookup(d.bindings[out].address, count(out)) : nullptr;
        if (mine == nullptr) { ++unread; continue; }
        ++made;
        const u64 n = std::min<u64>(u64{d.groups[0]} * 64, count(out) / 8);
        float worst = 0;
        for (u64 i = 0; i < n; ++i) {
            for (u64 k = 0; k < 3; ++k) {
                float a, b;
                std::memcpy(&a, &mine[8 * i + k], 4), std::memcpy(&b, words(out) + 8 * i + k, 4);
                differ += std::memcmp(&a, &b, 4) != 0;
                worst = std::max(worst, std::isfinite(a) && std::isfinite(b) ? std::fabs(a - b) : a == b || (std::isnan(a) && std::isnan(b)) ? 0.f : 1e9f);
            }
        }
        vertices += n;
        steps[out].push_back(worst);
    }
    for (const dataset::Dispatch& d : set.dispatches) { // control: the first result again with the bind pose moved by a centimetre
        if (std::stoull(d.program, nullptr, 16) != Core::NativeSkinCpu::ShaderHash) continue;
        std::vector<std::vector<u8>> b;
        for (const auto& x : d.bindings) b.push_back(x.piece.valid() ? set.Bytes(x.piece) : std::vector<u8>{});
        for (std::size_t i = 0; i + 32 <= b[2].size(); i += 32) { float x; std::memcpy(&x, &b[2][i], 4), x += 0.01f, std::memcpy(&b[2][i], &x, 4); }
        const auto w = [&](std::size_t i) { return reinterpret_cast<const u32*>(b[i].data()); };
        Core::NativeSkinCpu::ShadowDispatch({w(0), b[0].size() / 4, w(1), b[1].size() / 4, w(2), b[2].size() / 4, w(3), b[3].size() / 4, d.bindings[4].address, b[4].size() / 4, d.bindings[5].address, b[5].size() / 4, d.groups[0]});
        const u32* mine = Core::NativeSkinCpu::Lookup(d.bindings[4].address, b[4].size() / 4);
        u64 off = 0;
        const u64 n = std::min<u64>(u64{d.groups[0]} * 64, b[4].size() / 32);
        for (u64 i = 0; mine != nullptr && i < n; ++i) off += std::memcmp(&mine[8 * i], w(4) + 8 * i, 12) != 0;
        g_totals.Check("control: a bind pose a centimetre aside shows", n != 0 && off == n, std::to_string(off) + " of " + std::to_string(n) + " vertices");
        break;
    }
    if (!set.dispatches.empty()) g_totals.Check("poses made again are the game's, bit for bit", made != 0 && differ == 0, std::to_string(differ) + " coordinates");
    std::printf("skinning: %llu dispatches kept (", static_cast<unsigned long long>(set.dispatches.size()));
    for (const auto& [p, c] : by) std::printf(" %s x %llu", p.c_str(), static_cast<unsigned long long>(c));
    std::printf(" ), %llu made again on the CPU, %llu vertices, %llu of %llu coordinates not the same bits, %llu of another program, %llu without a result\n", static_cast<unsigned long long>(made), static_cast<unsigned long long>(vertices),
                static_cast<unsigned long long>(differ), static_cast<unsigned long long>(3 * vertices), static_cast<unsigned long long>(other), static_cast<unsigned long long>(unread));
    for (auto& [out, w] : steps) {
        std::sort(w.begin(), w.end());
        std::printf("  largest distance in a dispatch (program with its result at binding %llu): median %g, worst %g\n", static_cast<unsigned long long>(out), double(w[w.size() / 2]), double(w.back()));
    }
    // the poses the shadow pass read are the results of these dispatches
    // (kept are the dispatches from a burst's first cull on: what a frame read and no kept dispatch of its burst wrote was made before, and is only counted)
    u64 posed = 0, same = 0, differ_from_it = 0, older = 0, start = 0, end = 0, burst = ~0ull;
    for (const dataset::Frame& f : set.frames) {
        if (const u64 b = f.line["burst"]; b != burst) burst = b, start = end;
        const u64 until = f.dispatches_before;
        end = std::max(end, until);
        for (const auto& [range, copy] : f.buffers) {
            const dataset::Dispatch::Binding* from = nullptr;
            bool ever = false;
            for (const dataset::Dispatch& d : set.dispatches) {
                for (const auto& b : d.bindings) {
                    if (!b.written || b.address != range.first) continue;
                    ever = true;
                    if (d.order > start && d.order <= until) from = &b;
                }
            }
            older += ever && from == nullptr;
            if (from == nullptr) continue;
            ++posed;
            if (from->piece == copy.piece) { ++same; continue; }
            const auto a = set.Bytes(from->piece), b = set.Bytes(copy.piece); // (the two views of one buffer need not have the same size)
            if (std::memcmp(a.data(), b.data(), std::min(a.size(), b.size())) == 0) ++same;
            else ++differ_from_it;
        }
    }
    g_totals.Check("the poses a frame read are its last dispatches' results", differ_from_it == 0 && posed != 0, std::to_string(differ_from_it) + " of " + std::to_string(posed) + " are not");
    std::printf("  poses in frames that a kept dispatch made: %llu, the same bytes: %llu; made before their burst: %llu\n", static_cast<unsigned long long>(posed), static_cast<unsigned long long>(same), static_cast<unsigned long long>(older));
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return std::puts("replay DATASET [--cpu] [--frames A-B] [--json FILE]"), 2;
    headless::Pick pick = headless::Pick::Gpu;
    u64 first = 0, last = ~0ull;
    std::string out;
    bool pairing = false;
    std::optional<u64> explain, late;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--cpu") pick = headless::Pick::Cpu;
        else if (a == "--frames" && i + 1 < argc) (void)std::sscanf(argv[++i], "%llu-%llu", reinterpret_cast<unsigned long long*>(&first), reinterpret_cast<unsigned long long*>(&last));
        else if (a == "--pairing") pairing = true;
        else if (a == "--late" && i + 1 < argc) late = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "--explain" && i + 1 < argc) explain = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "--json" && i + 1 < argc) out = argv[++i];
    }
    dataset::Set set;
    if (const std::string why = set.Open(argv[1]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    Core::NativeGuest::g_image_base = set.about["image_base"];
    replay::Mapped memory; // the readers' moments alone: what they need and the capture lacks faults
    std::vector<replay::Range> places{{0x8'0000'0000ull, 0x8'4000'0000ull}, {0x10'0000'0000ull, 0x20'0000'0000ull}}; // the game's module, its memory
    // and the few pages the readers touched elsewhere (the pass's block lies in the port's own heap)
    std::set<u64> elsewhere;
    for (const dataset::Frame& f : set.frames) {
        for (const char* m : {"cull", "batches", "pass"}) {
            for (const replay::Run& r : set.Moment(f, m)) if (std::none_of(places.begin(), places.end(), [&](const replay::Range& x) { return r.address >= x.from && r.address < x.to; })) elsewhere.insert(r.address);
        }
    }
    for (const u64 page : elsewhere) {
        std::printf("outside the game's memory: page %s\n", Hex(page).c_str());
        places.push_back({page, page + replay::PageBytes});
    }
    if (const std::string why = memory.Reserve(places); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    std::printf("dataset: %zu frames, %zu given up, %zu pieces, %llu MiB\n", set.frames.size(), set.given_up.size(), set.pieces.Pieces(), static_cast<unsigned long long>(set.pieces.FileBytes() >> 20));
    if (pairing) return Pairing(set, memory), 0;
    Device device;
    device.Open(pick);
    if (late) {
        for (std::size_t i = 0; i + 1 < set.frames.size(); ++i) if (set.frames[i].Number() == *late) Late(set, set.frames[i], set.frames[i + 1], memory, device);
        std::fflush(stdout), std::_Exit(0);
    }
    if (explain) {
        for (const dataset::Frame& f : set.frames) if (f.Number() == *explain) Explain(set, f, memory, device);
        std::fflush(stdout), std::_Exit(0);
    }
    Mirror kept;
    u64 in_kept = 0, not_drawn = 0, exact = 0, mixes = 0, another = 0, same_texels = 0, near_texels = 0;
    json report = json::array();
    std::map<u64, replay::Name> state; // the whole memory: page -> a piece and where in it
    std::map<u64, u64> state_at;
    const auto lay = [&](const std::vector<replay::Run>& runs) {
        for (const replay::Run& r : runs) {
            const u64 bytes = *set.pieces.Bytes(r.name);
            for (u64 at = 0; at < bytes; at += replay::PageBytes) state[r.address + at] = r.name, state_at[r.address + at] = at;
        }
    };
    lay(set.Runs(set.about["base"]["runs"]));
    struct Seen { u64 id, stamp, handle, offset; replay::Name piece; };
    std::map<std::pair<u64, u64>, Seen> labels;
    std::map<u64, Seen> texture_labels;
    u64 believed = 0, needless = 0, changed = 0, textures_believed = 0, page_total = 0, page_other = 0;
    std::set<std::pair<u64, u64>> have;
    for (const dataset::Frame& f : set.frames) for (const auto& [k, b] : f.buffers) if (b.piece.valid()) have.insert(k);
    auto laid = set.memory.begin();
    std::size_t burst = ~0ull;
    for (const dataset::Frame& f : set.frames) {
        for (; laid != set.memory.end() && laid->first <= f.Number(); ++laid) lay(set.Runs(laid->second));
        if (f.Number() < first || f.Number() > last) continue;
        const std::string at = At(f);
        // the whole memory and what the readers saw at the cull are the same moment's
        std::map<replay::Name, std::vector<u8>> open;
        for (const replay::Run& r : set.Moment(f, "cull")) {
            ++page_total;
            const auto it = state.find(r.address);
            if (it != state.end() && open.size() > 256) open.clear();
            if (it == state.end()) { ++page_other; continue; }
            auto& bytes = open[it->second];
            if (bytes.empty()) bytes = set.Bytes(it->second);
            page_other += std::memcmp(bytes.data() + state_at[r.address], set.Bytes(r.name).data(), replay::PageBytes) != 0;
        }
        // facts
        Read r = ReadFrame(set, f, memory);
        if (!g_totals.Check("the readers find all they read in the capture", !r.missing, at + " lacks " + Hex(r.missing.value_or(0)))) continue;
        const ViewFacts& v = r.facts;
        const auto same_facts = CompareTexts(FactsText(v), set.Text(f, "facts"));
        g_totals.Check("facts as the running game had them", same_facts.same, at + " line " + std::to_string(same_facts.line) + "\n  here " + same_facts.ours.substr(0, 300) + "\n  game " + same_facts.theirs.substr(0, 300));
        // plan and commands: from nothing, and over the scene kept from frame to frame
        OfflineView fresh, over;
        const std::string refused = fresh.Make(v);
        if (f.line.contains("plan_refused")) { // (refused in the running game: here for the same reason, and no picture is claimed)
            std::printf("%s: not drawn, %s\n", at.c_str(), refused.c_str());
            g_totals.Check("refused as in the running game", refused == f.line["plan_refused"].get<std::string>(), at + " here: " + refused);
            ++not_drawn;
            continue;
        }
        if (!g_totals.Check("a plan", refused.empty(), at + " " + refused)) continue;
        const auto same_commands = CompareTexts(CommandsText(fresh.commands), set.Text(f, "commands"));
        g_totals.Check("commands as made in the running game", same_commands.same, at + " line " + std::to_string(same_commands.line) + ": " + same_commands.ours + " | " + same_commands.theirs);
        const auto bad = kept.Sync(v);
        const std::string over_refused = bad ? bad->detail : over.MakeOver(v, kept.Get());
        if (g_totals.Check("a plan over the kept scene", over_refused.empty(), at + " " + over_refused)) {
            g_totals.Check("the kept scene's plan is the fresh one's", PlanText(v, kept.Get(), over.schedule->pass) == PlanText(v, *fresh.scene, fresh.schedule->pass), at);
        }
        const auto edits = kept.Last();
        in_kept += edits.resets == 0;
        // the engine's selection and draws
        const json game_selection = json::parse(set.Text(f, "game_selection")), game_draws = json::parse(set.Text(f, "game_draws"));
        const std::set<u64> theirs(game_selection.begin(), game_selection.end()), mine(fresh.caster_objects.begin(), fresh.caster_objects.end());
        g_totals.Check("casters as the engine selected them", theirs == mine && r.selection.size() == game_selection.size(), at + ": " + std::to_string(mine.size()) + " here, " + std::to_string(theirs.size()) + " in the game");
        std::map<std::pair<u64, u64>, const Packet*> by_section;
        for (const Packet& p : fresh.schedule->pass.packets) {
            const ObjectFact& o = v.objects[fresh.scene->ObjectOf(p.instance)];
            by_section[{o.id, o.sections[p.section].id}] = &p;
        }
        u64 lost = 0, matrices = 0, ranges = 0;
        std::set<const Packet*> drawn;
        for (const json& d : game_draws) {
            const auto it = by_section.find({d[0], d[1]});
            if (it == by_section.end()) { ++lost; continue; }
            const Packet& p = *it->second;
            drawn.insert(&p);
            const std::array<u32, 16> m = d[8];
            bool equal = true;
            for (std::size_t row = 0; row < 4; ++row) for (std::size_t col = 0; col < 4; ++col) equal = equal && std::memcmp(&p.clip_from_object[4 * row + col], &m[4 * col + row], 4) == 0;
            matrices += !equal;
            ranges += d[2] == 2 ? (p.source == DrawSource::Single || (p.source == DrawSource::ProducerList && p.args_offset != d[5])) : (p.first_index != d[3] || p.index_count != d[4]);
        }
        u64 extra = 0;
        for (const Packet& p : fresh.schedule->pass.packets) extra += !drawn.contains(&p) && !v.objects[fresh.scene->ObjectOf(p.instance)].may_skip;
        g_totals.Check("every draw of the game is in the plan, and no other", lost == 0 && extra == 0 && f.line["game"]["unread"] == 0, at + ": " + std::to_string(lost) + " not in it, " + std::to_string(extra) + " only in it");
        g_totals.Check("matrices and index ranges as the game drew them", matrices == 0 && ranges == 0, at + ": " + std::to_string(matrices) + " matrices, " + std::to_string(ranges) + " ranges differ");
        // the picture
        const auto bytes = set.Bytes(dataset::Set::Of(f.line["reference"]["piece"]));
        const std::span<const float> reference{reinterpret_cast<const float*>(bytes.data()), bytes.size() / 4};
        std::string why;
        const auto picture = device.Draw(set, f, fresh, *fresh.scene, why);
        DepthDiff diff{};
        if (g_totals.Check("drawn from the capture alone", !picture.empty() && reference.size() == u64{N} * N, at + " " + why)) {
            diff = CompareDepth(picture, reference, N, 1.f);
            if (pick == headless::Pick::Cpu) another += 1, same_texels += diff.texels - diff.differing, near_texels += Near(picture, reference);
            else if (diff.differing == 0 && diff.drawn_theirs != 0) ++exact, g_totals.Check("the picture is the game's, bit for bit, or an exact mix of two versions", true);
            else {
                const auto next = std::find_if(set.frames.begin(), set.frames.end(), [&](const auto& g) { return g.Number() == f.Number() + 1 && g.line["burst"] == f.line["burst"]; });
                Mixed m;
                if (next != set.frames.end()) m = MixedVersions(set, f, v, ReadFrame(set, *next, memory).facts, reference, device);
                const bool is = m.left == 0 && m.in_order;
                g_totals.Check("the picture is the game's, bit for bit, or an exact mix of two versions", is, at + ": " + std::to_string(diff.differing) + " texels differ (largest " + std::to_string(diff.max_abs) + "), " + std::to_string(m.left) + " with the next frame's values in the draws they help");
                if (is) ++mixes, std::printf("%s: %llu texels are not the game's: its pass read a material while it was replaced, %llu of its later draws used the next frame's values. With just these drawn so: 0 differ\n", at.c_str(), static_cast<unsigned long long>(diff.differing), static_cast<unsigned long long>(m.late));
            }
        }
        // changes of the device's resources: is a stamp to be believed?
        for (const auto& [k, b] : f.buffers) {
            const Seen now{b.id, b.stamp, b.handle, b.offset, b.piece};
            const auto [it, unseen] = labels.try_emplace(k, now);
            if (unseen) continue;
            const Seen was = std::exchange(it->second, now);
            const bool same_label = was.id == now.id && was.stamp == now.stamp && was.handle == now.handle && was.offset == now.offset && b.watchable;
            changed += !(was.piece == now.piece), needless += !same_label && was.piece == now.piece;
            if (same_label) ++believed, g_totals.Check("a buffer with the same stamp has the same bytes", was.piece == now.piece, at + " " + Hex(k.first));
        }
        for (const auto& [view, t] : f.textures) {
            if (t.kept || !t.piece.valid()) continue;
            const Seen now{t.id, t.stamp, t.handle, 0, t.piece};
            const auto [it, unseen] = texture_labels.try_emplace(view, now);
            if (unseen) continue;
            const Seen was = std::exchange(it->second, now);
            if (was.id == now.id && was.stamp == now.stamp && was.handle == now.handle && t.watchable) ++textures_believed, g_totals.Check("a texture with the same stamp has the same texels", was.piece == now.piece, at + " " + Hex(view));
        }
        Cover(v, *fresh.scene, fresh.selection, have);
        g_coverage.cast.insert(mine.begin(), mine.end());
        std::printf("%s: %zu objects, %zu casters, %zu draws, %llu texels drawn, %llu differ; kept scene: %u objects, %u meshes, %u materials edited; memory: %llu pages changed\n", at.c_str(), v.objects.size(), mine.size(), fresh.schedule->pass.packets.size(),
                    static_cast<unsigned long long>(diff.drawn_ours), static_cast<unsigned long long>(diff.differing), edits.instances, edits.meshes, edits.materials, static_cast<unsigned long long>(f.line["memory"]["pages_changed"].get<u64>()));
        report.push_back({{"frame", f.Number()}, {"casters", mine.size()}, {"draws", fresh.schedule->pass.packets.size()}, {"texels", diff.drawn_ours}, {"differing", diff.differing}});
        // controls, once a burst: each must show
        if (const std::size_t b = f.line["burst"]; b != burst && !picture.empty()) {
            burst = b;
            const Packet& most = *std::max_element(fresh.schedule->pass.packets.begin(), fresh.schedule->pass.packets.end(), [](const Packet& x, const Packet& y) { return x.index_count < y.index_count; });
            ViewFacts less = v;
            less.objects.erase(less.objects.begin() + static_cast<std::ptrdiff_t>(fresh.scene->ObjectOf(most.instance)));
            OfflineView without;
            const std::string no = without.Make(less);
            const auto hole = no.empty() ? device.Draw(set, f, without, *without.scene, why) : std::vector<float>{};
            g_totals.Check("control: one object less shows", !hole.empty() && CompareDepth(hole, reference, N, 1.f).differing != 0, at);
            const auto moved = device.Draw(set, f, fresh, *fresh.scene, why, std::pair{most.vertex_buffer, std::function<void(std::vector<u8>&)>{[](std::vector<u8>& b2) {
                                                                                 for (std::size_t i = 0; i + 32 <= b2.size(); i += 32) { float x; std::memcpy(&x, &b2[i], 4), x += 0.01f, std::memcpy(&b2[i], &x, 4); }
                                                                             }}});
            g_totals.Check("control: one mesh a centimetre aside shows", !moved.empty() && CompareDepth(moved, reference, N, 1.f).differing != 0, at);
            if (const auto next = std::find_if(set.frames.begin(), set.frames.end(), [&](const auto& g) { return g.Number() == f.Number() + 1; }); pick == headless::Pick::Gpu && next != set.frames.end()) {
                const Change aside{std::pair{most.vertex_buffer, std::function<void(std::vector<u8>&)>{[](std::vector<u8>& b2) {
                                                 for (std::size_t i = 0; i + 32 <= b2.size(); i += 32) { float x; std::memcpy(&x, &b2[i], 4), x += 0.01f, std::memcpy(&b2[i], &x, 4); }
                                             }}}};
                g_totals.Check("control: two versions do not explain a moved mesh", MixedVersions(set, f, v, ReadFrame(set, *next, memory).facts, reference, device, aside).left != 0, at);
            }
            const Read gone = ReadFrame(set, f, memory, true);
            g_totals.Check("control: a page that is not there is said", gone.missing.has_value(), at);
        }
    }
    Skinning(set);
    if (!set.frames.empty()) Whole(set, set.frames.back(), memory, have);
    if (another != 0) std::printf("the software driver places and rounds depths its own way: its pictures are no bit comparison with the GPU's. %.3f %% of the texels are the same bits, %.3f %% within 1/1000\n", 100. * double(same_texels) / double(another * N * N), 100. * double(near_texels) / double(another * N * N));
    std::printf("whole memory against the readers' pages at the cull: %llu of %llu pages are other ones\n", static_cast<unsigned long long>(page_other), static_cast<unsigned long long>(page_total));
    std::printf("buffers from frame to frame: %llu with the same stamp, %llu changed, %llu stamped anew with the same bytes; textures copied again with the same stamp: %llu\n", static_cast<unsigned long long>(believed), static_cast<unsigned long long>(changed), static_cast<unsigned long long>(needless), static_cast<unsigned long long>(textures_believed));
    std::printf("kept scene: %llu frames without starting over; uploads %llu MiB, %llu taken from before\n", static_cast<unsigned long long>(in_kept), static_cast<unsigned long long>(device.uploaded >> 20), static_cast<unsigned long long>(device.reused));
    std::printf("coverage: %zu objects of the category, %zu cast in some frame, %zu with their vertices and indices in the set\n", g_coverage.objects.size(), g_coverage.cast.size(), g_coverage.buffers_there.size());
    std::printf("  as if the light reached all of them, packets by variant:");
    for (const auto& [k, n] : g_coverage.variants) std::printf(" %u: %llu", k, static_cast<unsigned long long>(n));
    std::puts("");
    for (const auto& [why, objects] : g_coverage.blocked) std::printf("  not drawable: %zu objects, %s\n", objects.size(), why.c_str());
    g_totals.Check("no validation message", device.d.validation == 0, std::to_string(device.d.validation));
    g_totals.Check("frames", !report.empty(), "none replayed");
    for (const auto& [what, n] : g_totals.n) std::printf("%s %-58s %llu held, %llu failed\n", n[1] == 0 ? "ok  " : "FAIL", what.c_str(), static_cast<unsigned long long>(n[0]), static_cast<unsigned long long>(n[1]));
    if (!out.empty()) std::ofstream{out} << report.dump(1) << "\n";
    std::printf("%s cave replay: %zu frames drawn (%llu the same bits, %llu an exact mix of two material versions in the game's own pass), %llu refused as in the game, %zu given up by the capture\n", g_totals.Failed() == 0 ? "PASS" : "FAIL", report.size(), static_cast<unsigned long long>(exact), static_cast<unsigned long long>(mixes), static_cast<unsigned long long>(not_drawn), set.given_up.size());
    std::fflush(stdout);
    std::_Exit(g_totals.Failed() == 0 ? 0 : 1); // (the process ends here: nothing is torn down)
}
