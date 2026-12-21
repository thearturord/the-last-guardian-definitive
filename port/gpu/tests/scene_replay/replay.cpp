// SPDX-License-Identifier: GPL-2.0-or-later
// The spotlight shadow of every captured frame, made again without the game: the capture's memory at its own addresses -> the same readers -> facts -> scene ->
// plan -> commands -> picture on this machine's device. Each step is held against what the running game had. A read of memory the capture lacks ends the frame
// with the address; nothing is made up. Output: one line per check that says something, then totals; two runs print the same.
//   replay DATASET [--cpu] [--frames A-B] [--json FILE] [--pairing] [--explain FRAME] [--earlier FRAME] [--late FRAME [--from FRAME]] [--light 2] [--pieces] [--texel X,Y] [--probes RUNS]
#include <cmath>
#include <set>
#include "content.h"
#include "common/headless.h"
#include "native/native_skin_cpu.h"
#include "shadow_scene/hidden.h"
#include "render_core/image_diff.h"
#include "scene_replay/guest.h"
#include "shadow_live/facts_text.h"
#include "shadow_live/gpu.h"
#include "shadow_live/offline.h"
#include "shadow_live/reader.h"
#include "verdicts.h"
#include "connected.h"
#include "accesses.h"

using namespace shadow;
using namespace shadow::live;
using dataset::json;
namespace {
const u32 N = Gpu::Size();
// Captured packed vertex modules and shadow_live/depth.vert index four vec4 rows.
// A 48-byte slice can join parts of two matrices and misattribute a change.
constexpr std::size_t MatrixBytes = 4 * 4 * sizeof(float);
static_assert(MatrixBytes == 64);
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
class Device : public dataset::Content {
public:
    Gpu ours;
    vk::QueryPool probes{}; ///< for a measuring pass
    u32 probe_count{};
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
                         .storage_alignment = d.gpu.getProperties().limits.minStorageBufferOffsetAlignment, .probes = probes};
        if (!Resolves(*plan.schedule, b, why)) return {};
        const std::array<std::span<const Command>, 1> unit{plan.commands};
        d.Run([&](vk::CommandBuffer cb) {
            if (probes) cb.resetQueryPool(probes, 0, probe_count);
            ours.Record(cb, {slot_, 0, 0}, unit, b);
        });
        const auto out = ours.Read(1);
        return {out.begin(), out.end()};
    }

private:
    vk::Image slot_;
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
    for (const auto& [n, runs] : set.memory) if (n <= dataset::Set::Order(f.line)) put(set.Runs(runs));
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
        u64 n = 0, bad = 0, sections = 0, triangles = 0, buffers = 0, there = 0, loose = 0;
        std::vector<u64> objects;
        if (memory.Guarded([&] { n = R<u32>(scene + 0x90 + 0x18 * c); for (u64 i = 0; i < n; ++i) objects.push_back(R<u64>(R<u64>(scene + 0x88 + 0x18 * c) + 8 * i)); })) { std::printf("  category %llu: its list is not in the set\n", static_cast<unsigned long long>(c)), ++unread; continue; }
        if (n == 0) continue;
        for (const u64 o : objects) {
            ObjectFact x1;
            ModelFact m;
            if (memory.Guarded([&] { x1 = Core::ShadowLive::ReadObject(o), m = Core::ShadowLive::ReadModel(x1.model); })) { ++bad; continue; }
            for (const SectionFact& s : x1.sections) ++sections, triangles += s.triangles;
            if (m.vertices.address == 0) continue;
            const bool indexed = m.indices.address != 0; // (effect quads, categories 9 to 12, are drawn without indices)
            ++buffers, loose += !indexed, there += have.contains({m.vertices.address, m.vertices.bytes}) && (!indexed || have.contains({m.indices.address, m.indices.bytes}));
        }
        all += n, unread += bad;
        std::printf("  category %llu: %llu objects, %llu not readable, %llu sections, %llu triangles; geometry: %llu objects name theirs, %llu of them without indices, %llu in the set as the device had it\n", static_cast<unsigned long long>(c), static_cast<unsigned long long>(n),
                    static_cast<unsigned long long>(bad), static_cast<unsigned long long>(sections), static_cast<unsigned long long>(triangles), static_cast<unsigned long long>(buffers), static_cast<unsigned long long>(loose), static_cast<unsigned long long>(there));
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
// A burst has no successor at its last interval, but the same camera
// recording has a second, later CPU memory sweep. Only offer that one
// actual material version. Do not extrapolate animated UVs, draw from
// another burst, change geometry, or use the delta to infer constants.
Mixed CameraMaterial(const dataset::Set& set, const dataset::Frame& f, const ViewFacts& now,
                     replay::Mapped& memory, std::span<const float> game, Device& device) {
    const dataset::Frame* camera=nullptr;
    for(const auto& p:set.passes){
        if(!p.line.is_object() || p.line.at("pass")!="gbuffer" || p.Number()!=f.Number())continue;
        if(camera || p.line.at("burst")!=f.line.at("burst") || !p.line.contains("memory_pass"))return {};
        camera=&p;
    }
    if(!camera || !f.line.contains("memory") || !set.given_up.empty())return {};
    const auto& g=camera->line;
    const auto first=dataset::Set::Order(f.line);
    const auto end=dataset::Set::Order(g,"memory_pass");
    if(!g.contains("memory_batches") || first+1!=dataset::Set::Order(g,"memory_batches") ||
       first+2!=end || !set.memory.contains(end) || set.memory.at(end)!=g.at("memory_pass").at("runs").get<std::string>() ||
       g.at("memory_pass").at("unreadable")!=0)return {};
    memory.Clear();
    if(!memory.Put(set.Runs(set.about.at("base").at("runs")),set.pieces).empty())return {};
    for(u64 i=1;i<=end;i++){
        if(!set.memory.contains(i) || !memory.Put(set.Runs(set.memory.at(i)),set.pieces).empty())return {};
    }
    ViewFacts late=now;
    u64 changed=0;
    bool valid=true;
    const auto fault=memory.Guarded([&]{
        for(auto& [id,m]:late.materials){
            if(!m.constants)continue;
            MaterialFact candidate{};
            if(!Core::ShadowLive::ReadMaterial(id,candidate) || !candidate.constants ||
               m.surface_code!=candidate.surface_code || m.surface_sub!=candidate.surface_sub ||
               m.flags!=candidate.flags || m.word_d0!=candidate.word_d0 ||
               m.own_word!=candidate.own_word || m.texture!=candidate.texture ||
               m.columns!=candidate.columns){valid=false;return;}
            if(m.constants!=candidate.constants)++changed;
            m.constants=candidate.constants;
        }
    });
    memory.Clear();
    if(fault || !valid || !changed)return {};
    auto test=MixedVersions(set,f,now,late,game,device,{},true);
    if(!test.left && test.in_order){
        // A one-pixel error outside the shadow depth range cannot be
        // explained by cutting out more or less of any mesh.
        std::vector<float> damaged(game.begin(),game.end());
        damaged.at(0)=-1.f;
        const auto control=MixedVersions(set,f,now,late,damaged,device);
        if(!control.left || control.left==~0ull || control.tried!=test.tried)return {};
        std::printf("frame %llu: same camera sweep %llu, %llu materials changed, damaged depth refused\n",
            (unsigned long long)f.Number(),(unsigned long long)end,(unsigned long long)changed);
    }
    return test;
}
/// Meshes made of pieces: their matrices stand in one buffer that is written in place every frame. Does the game's picture have some pieces as they were in frame g? Each piece of
/// f's that brings the picture nearer takes g's matrix and keeps it. `left` 0: the picture is exactly f with those pieces of g
struct Pieces { u64 before{~0ull}, left{~0ull}; std::string taken; };
Pieces PiecesOf(const dataset::Set& set, const dataset::Frame& f, const dataset::Frame& g, const OfflineView& whole, std::span<const float> game, Device& device) {
    Pieces out;
    std::string why;
    const auto left = [&](const Change& c) {
        const auto p = device.Draw(set, f, whole, *whole.scene, why, c);
        return p.empty() ? ~0ull : CompareDepth(p, game, N, 1.f).differing;
    };
    out.before = out.left = left({});
    std::set<Key> tried;
    for (const Packet& p : whole.schedule->pass.packets) {
        const Key k = p.packed_matrices;
        if (!k.valid() || !tried.insert(k).second) continue;
        const BufferFact& b = whole.scene->buffers.at(k);
        const auto a = f.buffers.find({b.address, b.bytes}), c = g.buffers.find({b.address, b.bytes});
        if (a == f.buffers.end() || c == g.buffers.end() || a->second.piece == c->second.piece) continue;
        const auto other = set.Bytes(c->second.piece);
        std::vector<u8> mixed = set.Bytes(a->second.piece);
        // runs of neighbours too: links that stand over the same texels bring the picture nearer only together
        for (bool better = out.left != 0; better && out.left != 0;) {
            better = false;
            for (const std::size_t run : {1, 2, 3, 4, 6, 8}) for (std::size_t m = 0; out.left != 0 && (m + run) * MatrixBytes <= mixed.size(); ++m) {
                if (std::memcmp(mixed.data() + m * MatrixBytes, other.data() + m * MatrixBytes, run * MatrixBytes) == 0) continue;
                auto t = mixed;
                std::memcpy(t.data() + m * MatrixBytes, other.data() + m * MatrixBytes, run * MatrixBytes);
                const u64 n = left(Change{std::pair{k, std::function<void(std::vector<u8>&)>{[&](std::vector<u8>& to) { to = t; }}}});
                if (n < out.left) better = true, out.left = n, mixed = std::move(t), out.taken += " " + Hex(b.address) + "[" + std::to_string(m) + (run > 1 ? ".." + std::to_string(m + run - 1) : "") + "]";
            }
        }
    }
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
        const Pieces pieces = PiecesOf(set, f, g, whole, game, device);
        std::printf("  with single pieces as in frame %llu: %llu -> %llu texels differ,%s\n", static_cast<unsigned long long>(g.Number()), static_cast<unsigned long long>(pieces.before), static_cast<unsigned long long>(pieces.left), pieces.taken.empty() ? " none of them" : pieces.taken.c_str());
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

/// The frame with the matrices of piece meshes as they were in every other frame of the set (any pass of that frame holds them): what the named texels become, and how many change
void Earlier(const dataset::Set& set, const dataset::Frame& f, replay::Mapped& memory, Device& device, std::span<const std::array<u32, 2>> texels) {
    const Read r = ReadFrame(set, f, memory);
    OfflineView whole;
    std::string why;
    if (r.missing || !whole.Make(r.facts).empty()) return;
    const auto own = device.Draw(set, f, whole, *whole.scene, why);
    std::set<Key> tried;
    for (const Packet& p : whole.schedule->pass.packets) {
        const Key k = p.packed_matrices;
        if (!k.valid() || !tried.insert(k).second) continue;
        const BufferFact& b = whole.scene->buffers.at(k);
        std::map<std::pair<u64, u64>, std::pair<std::string, replay::Name>> versions; // (stamp, frame) -> where from
        for (const auto* list : {&set.frames, &set.passes}) for (const dataset::Frame& g : *list) if (const auto c = g.buffers.find({b.address, b.bytes}); c != g.buffers.end() && c->second.piece.valid()) versions.try_emplace({c->second.stamp, 0}, At(g), c->second.piece);
        std::printf("%s, matrices %s of object %s, %zu versions\n", At(f).c_str(), Hex(b.address).c_str(), Hex(r.facts.objects[whole.scene->ObjectOf(p.instance)].id).c_str(), versions.size());
        std::vector<float> last, alone_before;
        std::vector<u8> before;
        for (const auto& [at, from] : versions) {
            const auto bytes = set.Bytes(from.second);
            const auto x = device.Draw(set, f, whole, *whole.scene, why, Change{std::pair{k, std::function<void(std::vector<u8>&)>{[&](std::vector<u8>& to) { to = bytes; }}}});
            u32 moved = 0;
            for (std::size_t m = 0; !before.empty() && m + MatrixBytes <= bytes.size(); m += MatrixBytes) moved += std::memcmp(bytes.data() + m, before.data() + m, MatrixBytes) != 0;
            std::printf("  written %llu (%s): %llu texels from this frame's, %llu from the version before, %u pieces moved;", static_cast<unsigned long long>(at.first), from.first.c_str(), static_cast<unsigned long long>(CompareDepth(x, own, N, 1.f).differing),
                        static_cast<unsigned long long>(last.empty() ? 0 : CompareDepth(x, last, N, 1.f).differing), moved);
            for (const auto& t : texels) std::printf(" (%u,%u) %.6f", t[0], t[1], double(x[std::size_t{t[1]} * N + t[0]]));
            Pass one = whole.schedule->pass; // (and the object alone: what stands in front of it moves too)
            std::erase_if(one.packets, [&](const Packet& q) { return !(q.packed_matrices == k); });
            OfflineView alone;
            if (alone.Finish(std::move(one), *whole.scene).empty()) {
                const auto y = device.Draw(set, f, alone, *whole.scene, why, Change{std::pair{k, std::function<void(std::vector<u8>&)>{[&](std::vector<u8>& to) { to = bytes; }}}});
                std::printf(" | alone (change %llu):", static_cast<unsigned long long>(alone_before.empty() ? 0 : CompareDepth(y, alone_before, N, 1.f).differing));
                for (const auto& t : texels) std::printf(" %.6f", double(y[std::size_t{t[1]} * N + t[0]]));
                alone_before = y;
            }
            std::printf("\n");
            last = x, before = bytes;
        }
    }
}
/// One object away, over its poses (every version of its matrices in the set) and over the values the see-through materials have in every frame of the set: how many texels show it,
/// the first in scan order (what a live check names), the largest gap. And the same with its matrices all zero, as a buffer holds before its first write
void Away(const dataset::Set& set, const dataset::Frame& f, u64 object, replay::Mapped& memory, Device& device) {
    const Read r = ReadFrame(set, f, memory);
    if (r.missing) return;
    for (const dataset::Frame& g : set.frames) {
        ViewFacts v = r.facts;
        if (const Read other = ReadFrame(set, g, memory); !other.missing) for (auto& [id, m] : v.materials) if (const auto it = other.facts.materials.find(id); it != other.facts.materials.end() && m.constants && it->second.constants) m.constants = it->second.constants;
        OfflineView with, without;
        std::string why;
        if (!with.Make(v).empty()) continue;
        Pass less = with.schedule->pass;
        Key matrices;
        std::erase_if(less.packets, [&](const Packet& p) { const bool it = v.objects[with.scene->ObjectOf(p.instance)].id == object; if (it) matrices = p.packed_matrices; return it; });
        if (!without.Finish(std::move(less), *with.scene).empty()) continue;
        const auto b = device.Draw(set, f, without, *with.scene, why);
        const auto say = [&](const char* what, const std::vector<float>& a) {
            const DepthDiff d = CompareDepth(a, b, N, 1.f);
            std::size_t first = 0;
            while (first < a.size() && std::memcmp(&a[first], &b[first], 4) == 0) ++first;
            std::printf("  materials of frame %llu, %s: seen in %llu texels, box %u,%u .. %u,%u, largest %.4f", static_cast<unsigned long long>(g.Number()), what, static_cast<unsigned long long>(d.differing), d.x0, d.y0, d.x1, d.y1, double(d.max_abs));
            if (first < a.size()) std::printf(", first (%zu,%zu) %.6f, behind it %.6f", first % N, first / N, double(a[first]), double(b[first]));
            std::printf("\n");
        };
        std::set<replay::Name> seen;
        const auto& at = with.scene->buffers.at(matrices);
        for (const auto* list : {&set.frames, &set.passes}) for (const dataset::Frame& h : *list) if (const auto c = h.buffers.find({at.address, at.bytes}); c != h.buffers.end() && c->second.piece.valid() && seen.insert(c->second.piece).second) {
            const auto bytes = set.Bytes(c->second.piece);
            say(("pose of " + At(h)).c_str(), device.Draw(set, f, with, *with.scene, why, Change{std::pair{matrices, std::function<void(std::vector<u8>&)>{[&](std::vector<u8>& to) { to = bytes; }}}}));
        }
        say("matrices all zero", device.Draw(set, f, with, *with.scene, why, Change{std::pair{matrices, std::function<void(std::vector<u8>&)>{[&](std::vector<u8>& to) { std::fill(to.begin(), to.end(), u8{0}); }}}}));
    }
}
// Replay page deltas in recording order. Different runs can overlap, so
// address-sorted runs can revert newer bytes or count them twice.
struct MatrixSnapshot {
    std::vector<u8> bytes, valid;
    explicit MatrixSnapshot(std::size_t n) : bytes(n), valid(n) {}
    void Apply(const dataset::Set& set, const std::string& name, u64 address) {
        for (const dataset::Run& run : set.Runs(name)) {
            const auto length = set.pieces.Bytes(run.name);
            if (!length || run.address >= address + bytes.size() ||
                (run.address <= address && address - run.address >= *length)) continue;
            const auto b = set.Bytes(run.name);
            const auto first = std::max(run.address,address);
            const auto count = std::min(b.size()-(first-run.address),bytes.size()-(first-address));
            std::copy_n(b.begin()+(first-run.address),count,bytes.begin()+(first-address));
            std::fill_n(valid.begin()+(first-address),count,1);
        }
    }
    std::size_t Count() const { return std::count(valid.begin(),valid.end(),1); }
};
/// One object alone with a version of its matrices taken from a look at the memory: the bits at the launches' texels
void AloneAt(const dataset::Set& set, const dataset::Frame& f, u64 object, replay::Mapped& memory, Device& device, u64 address, u64 look, std::span<const std::array<u32, 2>> texels) {
    MatrixSnapshot snap(1920);
    const auto& bytes=snap.bytes;
    snap.Apply(set,set.about["base"]["runs"].get<std::string>(),address);
    for (const auto& [order,name] : set.memory) if (order<=look) snap.Apply(set,name,address);
    if (!g_totals.Check("pose history covers every byte",snap.Count()==bytes.size(),Hex(address))) return;
    const Read r = ReadFrame(set, f, memory);
    OfflineView whole, alone;
    std::string why;
    if (r.missing || !whole.Make(r.facts).empty()) return;
    Pass one = whole.schedule->pass;
    Key matrices;
    std::erase_if(one.packets, [&](const Packet& p) { const bool it = r.facts.objects[whole.scene->ObjectOf(p.instance)].id == object; if (it) matrices = p.packed_matrices; return !it; });
    if (!g_totals.Check("pose belongs to this object",matrices.valid() &&
        whole.scene->buffers.at(matrices).address==address && whole.scene->buffers.at(matrices).bytes==bytes.size(),Hex(object))) return;
    if (!alone.Finish(std::move(one), *whole.scene).empty()) return;
    const auto y = device.Draw(set, f, alone, *whole.scene, why, Change{std::pair{matrices, std::function<void(std::vector<u8>&)>{[&](std::vector<u8>& to) { to = bytes; }}}});
    if (!g_totals.Check("pose image available",y.size()==std::size_t{N}*N,why)) return;
    std::printf("  matrices of look %llu (%s), the object alone:", static_cast<unsigned long long>(look), replay::NameOf(bytes).Text().substr(0, 8).c_str());
    for (const auto& t : texels) { const float v = y[std::size_t{t[1]} * N + t[0]]; std::printf(" (%u,%u) %.7f %08x", t[0], t[1], double(v), std::bit_cast<u32>(v)); }
    std::printf("\n");
}
/// Memory at one address in every look at the whole memory the set has, frames that were given up included
void History(const dataset::Set& set, u64 address, u64 bytes) {
    MatrixSnapshot snap(bytes);
    const auto& at=snap.bytes;
    std::map<u64,std::string> looks=set.memory;
    looks.emplace(0,set.about["base"]["runs"].get<std::string>());
    for (const auto& [order,name] : looks) {
        snap.Apply(set,name,address);
        const auto held=snap.Count();
        if (held!=bytes) {
            std::printf("  look %llu: %zu of %zu bytes held, UNAVAILABLE\n",static_cast<unsigned long long>(order),held,at.size());
            continue;
        }
        std::printf("  look %llu: %llu of %llu bytes held, %s, first matrix", static_cast<unsigned long long>(order), static_cast<unsigned long long>(held), static_cast<unsigned long long>(bytes), std::all_of(at.begin(), at.end(), [](u8 x) { return x == 0; }) ? "ALL ZERO" : replay::NameOf(at).Text().substr(0, 8).c_str());
        for (u32 k = 0; k < 16; ++k) { float x; std::memcpy(&x, at.data() + 4 * k, 4); std::printf(" %.3f", double(x)); }
        std::printf("\n");
    }
}
/// Can PiecesOf tell? A picture with pieces 4 to 8 of every such mesh taken from the next frame on purpose must be found again, and the frame's own picture must need none
void PiecesControl(const dataset::Set& set, const dataset::Frame& f, const dataset::Frame& g, replay::Mapped& memory, Device& device) {
    const Read r = ReadFrame(set, f, memory);
    OfflineView whole;
    std::string why;
    if (r.missing || !whole.Make(r.facts).empty()) return;
    const auto own = device.Draw(set, f, whole, *whole.scene, why);
    for (const Packet& p : whole.schedule->pass.packets) {
        const Key k = p.packed_matrices;
        if (!k.valid()) continue;
        const BufferFact& b = whole.scene->buffers.at(k);
        const auto a = f.buffers.find({b.address, b.bytes}), c = g.buffers.find({b.address, b.bytes});
        if (b.bytes < 9 * MatrixBytes || a == f.buffers.end() || c == g.buffers.end() || a->second.piece == c->second.piece) continue;
        const auto mixed = device.Draw(set, f, whole, *whole.scene, why, Change{std::pair{k, std::function<void(std::vector<u8>&)>{[&](std::vector<u8>& to) {
            const auto other = set.Bytes(c->second.piece);
            std::memcpy(to.data() + 4 * MatrixBytes, other.data() + 4 * MatrixBytes, 5 * MatrixBytes);
        }}}});
        const Pieces found = PiecesOf(set, f, g, whole, mixed, device), none = PiecesOf(set, f, g, whole, own, device);
        std::printf("%s, pieces 4 to 8 of %s as in frame %llu on purpose: %llu texels, then %llu with%s\n", At(f).c_str(), Hex(b.address).c_str(), static_cast<unsigned long long>(g.Number()), static_cast<unsigned long long>(found.before), static_cast<unsigned long long>(found.left), found.taken.c_str());
        g_totals.Check("control: pieces mixed on purpose are found again, exactly", found.before != 0 && found.left == 0 && found.before != ~0ull, At(f));
        g_totals.Check("control: the frame's own picture needs no other piece", none.before == 0 && none.taken.empty(), At(f));
        return;
    }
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
    std::set<Key> tried; // (every buffer whose contents are others in the next frame: poses, and the matrices of meshes made of pieces, which are written in place)
    for (const Packet& p : whole.schedule->pass.packets) {
        for (const auto& [what, k] : {std::pair{"pose", p.vertex_buffer}, {"matrices", p.packed_matrices}, {"ids", p.packed_ids}, {"cell table", p.cell_table}, {"records", p.records}}) {
            if (!k.valid() || !tried.insert(k).second) continue;
            const BufferFact& b = whole.scene->buffers.at(k);
            const auto a = f.buffers.find({b.address, b.bytes}), c = g.buffers.find({b.address, b.bytes});
            if (a == f.buffers.end() || c == g.buffers.end() || a->second.piece == c->second.piece) continue;
            if (k == p.packed_matrices) for (std::size_t m = 0, all = b.bytes / MatrixBytes; m < all; ++m) { // (one piece alone: a write that was only partly there)
                say("  matrix " + std::to_string(m) + " of " + std::to_string(all) + " of " + Hex(r.facts.objects[whole.scene->ObjectOf(p.instance)].id), device.Draw(set, f, whole, *whole.scene, why, Change{std::pair{k, std::function<void(std::vector<u8>&)>{[&, m](std::vector<u8>& to) {
                    const auto other = set.Bytes(c->second.piece);
                    std::memcpy(to.data() + m * MatrixBytes, other.data() + m * MatrixBytes, MatrixBytes);
                }}}}));
            }
            say(std::string(what) + " of " + Hex(r.facts.objects[whole.scene->ObjectOf(p.instance)].id), device.Draw(set, f, whole, *whole.scene, why, Change{std::pair{k, std::function<void(std::vector<u8>&)>{[&](std::vector<u8>& to) { to = set.Bytes(c->second.piece); }}}}));
        }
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

/// A box whose corners are all in front of the light (otherwise its place says nothing)
bool clip_free(const std::array<float, 4>& b) { return b[0] > -1e5f && b[2] < 1e5f && b[1] > -1e5f && b[3] < 1e5f; }
int main(int argc, char** argv) {
    if (N != igpu::Standard) { std::fprintf(stderr, "Replay requires 2048 shadow fixtures.\n"); return 2; }
    if (argc < 2) return std::puts("replay DATASET [--light 2] [--cpu] [--frames A-B] [--json FILE]"), 2;
    headless::Pick pick = headless::Pick::Gpu;
    u64 first = 0, last = ~0ull;
    std::string out;
    bool pairing = false, second = false;
    std::ofstream uses; // (--uses FILE: what every frame's pass declares, for chain.cpp)
    std::ofstream told; // (--verdicts FILE: the word on every frame's picture, for live.cpp)
    std::optional<u64> explain, late, earlier, from;
    u64 history{}; // (from: the frame the late input comes from, when it is not the next)
    u32 probe_runs = 0; // (the culling's own measurement, this often, against the pictures)
    bool texel = false; // (what lies behind one texel of the slot, layer by layer)
    std::array<u32, 2> texel_at{};
    u64 object = 0; // (one object's movement: its transform at each moment, the game's draw of it, whether the live check can see it)
    bool pieces = false; // (which of the largest pieces the light sees)
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--cpu") pick = headless::Pick::Cpu;
        else if (a == "--frames" && i + 1 < argc) (void)std::sscanf(argv[++i], "%llu-%llu", reinterpret_cast<unsigned long long*>(&first), reinterpret_cast<unsigned long long*>(&last));
        else if (a == "--uses" && i + 1 < argc) uses.open(argv[++i], std::ios::trunc);
        else if (a == "--verdicts" && i + 1 < argc) told.open(argv[++i], std::ios::trunc);
        else if (a == "--light" && i + 1 < argc) second = std::string_view{argv[++i]} == "2";
        else if (a == "--pairing") pairing = true;
        else if (a == "--pieces") pieces = true;
        else if (a == "--object" && i + 1 < argc) object = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "--probes" && i + 1 < argc) probe_runs = static_cast<u32>(std::strtoul(argv[++i], nullptr, 0));
        else if (a == "--texel" && i + 1 < argc) texel = std::sscanf(argv[++i], "%u,%u", &texel_at[0], &texel_at[1]) == 2;
        else if (a == "--late" && i + 1 < argc) late = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "--history" && i + 1 < argc) history = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "--earlier" && i + 1 < argc) earlier = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "--from" && i + 1 < argc) from = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "--explain" && i + 1 < argc) explain = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "--json" && i + 1 < argc) out = argv[++i];
    }
    dataset::Set set;
    if (const std::string why = set.Open(argv[1]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    if (second) { // the second light's passes instead of the first's: the same replay, the same checks; the look at the whole memory is the frame's
        std::vector<dataset::Frame> its;
        for (dataset::Frame& p : set.passes) {
            if (p.line["pass"] != "second_light") continue;
            const auto f = std::find_if(set.frames.begin(), set.frames.end(), [&](const auto& x) { return x.Number() == p.Number(); });
            if (f == set.frames.end()) { std::printf("second light of frame %llu: its frame was given up\n", static_cast<unsigned long long>(p.Number())); continue; }
            p.line["memory"] = f->line["memory"], its.push_back(std::move(p));
        }
        set.frames = std::move(its);
        if (set.frames.empty()) return std::puts("FAIL the dataset has no pass of the second light"), 1;
    }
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
        if (from) for (const dataset::Frame& f : set.frames) for (const dataset::Frame& g : set.frames) if (f.Number() == *late && g.Number() == *from) Late(set, f, g, memory, device);
        std::fflush(stdout), std::_Exit(0);
    }
    if (history != 0 && object == 0) { History(set, history, 1920); return 0; }
    if (earlier) {
        if (object != 0) {
            static constexpr std::array<std::array<u32, 2>, 4> seen{{{382, 518}, {382, 520}, {393, 517}, {392, 522}}}; // two1, two3, two4, rope1
            if (history != 0) { for (const u64 look : {1, 6, 9, 27, 33, 36}) for (const dataset::Frame& f : set.frames) if (f.Number() == *earlier) AloneAt(set, f, object, memory, device, history, look, seen); return g_totals.Failed()!=0 || g_totals.n.empty(); }
            for (const dataset::Frame& f : set.frames) if (f.Number() == *earlier) Away(set, f, object, memory, device);
            return 0;
        }
        static constexpr std::array<std::array<u32, 2>, 4> seen{{{382, 518}, {382, 520}, {393, 517}, {392, 522}}}; // two1, two3, two4, rope1
        for (const dataset::Frame& f : set.frames) if (f.Number() == *earlier) Earlier(set, f, memory, device, seen);
        return 0;
    }
    if (explain) {
        for (std::size_t i = 0; i + 1 < set.frames.size(); ++i) if (set.frames[i].Number() == *explain) PiecesControl(set, set.frames[i], set.frames[i + 1], memory, device);
        for (const dataset::Frame& f : set.frames) if (f.Number() == *explain) Explain(set, f, memory, device);
        std::fflush(stdout), std::_Exit(g_totals.Failed() != 0);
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
        for (; laid != set.memory.end() && laid->first <= dataset::Set::Order(f.line); ++laid) lay(set.Runs(laid->second));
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
        if (object != 0) {
            const auto show = [&](const char* when) {
                memory.Clear();
                if (const std::string why = memory.Put(set.Moment(f, when), set.pieces); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), void();
                std::array<float, 16> w{};
                u32 listed = 0, length = 0, there = 0;
                const bool known = !memory.Guarded([&] { w = Core::ShadowLive::ReadObject(object).world; });
                const bool lists = !memory.Guarded([&] {
                    using Core::NativeGuest::R;
                    const u64 view = f.line["frame_view"], list = R<u64>(view + 0x478);
                    length = R<u32>(view + 0x480);
                    for (u32 i = 0; i < std::min(length, 16384u); ++i) listed += R<u64>(R<u64>(list + 8ull * i) + 0x70) == object, ++there;
                });
                std::printf("  %-7s world %s", when, known ? "" : "not recorded");
                if (known) for (std::size_t i = 0; i < 16; ++i) std::printf("%.5f ", double(w[i]));
                std::printf("| main list %s: %u entries, %u of them it\n", lists ? "read" : "not recorded whole", length, listed);
            };
            std::printf("%s object %s\n", at.c_str(), Hex(object).c_str());
            for (const char* when : {"cull", "batches", "pass"}) show(when);
        }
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
        if (uses.is_open()) {
            accesses::Pass p{f.Number(), second ? "light 2" : "light 1", {}};
            for (const Use& u : fresh.schedule->uses) {
                if (u.stage == Stage::DepthTarget) p.all.insert({true, 0xa7'0000'0000ull + (second ? 2 : 1), 1, u.stage, u.write}); // (the light's own slice of the atlas)
                else if (u.stage == Stage::Pixel) p.all.insert({true, fresh.scene->textures.at(u.resource), 1, u.stage, u.write});
                else p.all.insert({false, fresh.scene->buffers.at(u.resource).address + u.offset, u.bytes, u.stage, u.write});
            }
            accesses::Write(uses, p);
        }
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
            verdicts::One said{verdicts::Kind::Unexplained, verdicts::Print(picture), verdicts::Print(reference), diff.differing};
            if (pick != headless::Pick::Cpu && diff.differing == 0 && diff.drawn_theirs != 0) said.kind = verdicts::Kind::Equal;
            if (pick == headless::Pick::Cpu) another += 1, same_texels += diff.texels - diff.differing, near_texels += Near(picture, reference);
            else if (diff.differing == 0 && diff.drawn_theirs != 0) ++exact, g_totals.Check("the picture is the game's, bit for bit, or an exact mix of two versions", true);
            else {
                const auto next = std::find_if(set.frames.begin(), set.frames.end(), [&](const auto& g) { return g.Number() == f.Number() + 1 && g.line["burst"] == f.line["burst"]; });
                Mixed m;
                if (next != set.frames.end()) m = MixedVersions(set, f, v, ReadFrame(set, *next, memory).facts, reference, device);
                const bool tail=next==set.frames.end() && std::getenv("TLG_M5_TAIL_REFERENCE");
                if(tail)m=CameraMaterial(set,f,v,memory,reference,device);
                const bool is = m.left == 0 && m.in_order;
                g_totals.Check("the picture is the game's, bit for bit, or an exact mix of two versions", is, at + ": " + std::to_string(diff.differing) + " texels differ (largest " + std::to_string(diff.max_abs) + "), " + (m.left==~0ull ? "no paired later version" : std::to_string(m.left)+" with the recorded later values"));
                if (is) said.kind = verdicts::Kind::Mix;
                if (is) ++mixes, std::printf("%s: %llu raw differing texels. Substituting %s values on %llu later draws in game order reproduces every bit.\n", at.c_str(), static_cast<unsigned long long>(diff.differing), tail ? "same-interval camera" : "next-frame", static_cast<unsigned long long>(m.late));
            }
            // Build the published-material oracle from the original object's
            // draw list, in its order. It never uses the live library's image.
            // Unlike the native plan, exclude even those extra hidden sections
            // that would be legal to draw. Require the exact timing proof above.
            if (told.is_open() && connected::Directory() && std::getenv("TLG_PUBLISHED_REFERENCE")) {
                Pass ordered = fresh.schedule->pass;
                ordered.packets.clear();
                bool valid = !lost && !matrices && !ranges && !extra && !game_draws.empty()
                    && said.kind != verdicts::Kind::Unexplained && !f.line["game"]["unread"].get<u64>();
                if (valid) for (const json& d : game_draws) {
                    Packet p = *by_section.at({d[0],d[1]});
                    const std::array<u32,16> words = d[8];
                    for (int row=0; row<4; ++row) for (int col=0; col<4; ++col)
                        std::memcpy(&p.clip_from_object[4*row+col], &words[4*col+row], 4);
                    ordered.packets.push_back(p);
                }
                OfflineView oracle;
                valid = valid && oracle.Finish(std::move(ordered), *fresh.scene).empty();
                if (valid) {
                    auto expected = device.Draw(set, f, oracle, *fresh.scene, why);
                    valid = expected.size()==reference.size() &&
                        !std::memcmp(expected.data(),picture.data(),expected.size()*sizeof(float));
                    if (valid) {
                        const u64 type=f.line.at("view_type");
                        connected::Write(f.Number(),"published",type,expected);
                        connected::Write(f.Number(),"original",type,bytes);
                    }
                }
                g_totals.Check("recorded draw order with published values", valid, at+" invalid published reference "+why);
            }
            if (told.is_open()) told << verdicts::Line(f.Number(), said) << std::endl;
        }
        if (object != 0) {
            for (const Packet& p : fresh.schedule->pass.packets) {
                const ObjectFact& o = v.objects[fresh.scene->ObjectOf(p.instance)];
                if (o.id != object) continue;
                const auto& b = fresh.scene->buffers.at(p.vertex_buffer);
                const auto copy = f.buffers.find({b.address, b.bytes});
                std::printf("  drawn: vertices %s + %llu (stride %u, base %d, piece %s), indices %u at %u, source %u, posed %d, box %.4f %.4f %.4f .. %.4f %.4f %.4f, clip", Hex(b.address).c_str(), static_cast<unsigned long long>(b.bytes), p.vertex_stride, p.base_vertex,
                            copy != f.buffers.end() ? Hex(std::hash<std::string>{}(std::string(reinterpret_cast<const char*>(&copy->second.piece), sizeof copy->second.piece))).c_str() : "none", p.index_count, p.first_index, static_cast<u32>(p.source), int(p.posed),
                            double(o.box[0]), double(o.box[1]), double(o.box[2]), double(o.box[4]), double(o.box[5]), double(o.box[6]));
                for (const float m : p.clip_from_object) std::printf(" %.6f", double(m));
                std::printf("\n");
                for (const auto& [what, k] : {std::pair{"packed ids", p.packed_ids}, {"packed matrices", p.packed_matrices}, {"cell ids", p.cell_ids}, {"cell table", p.cell_table}, {"blend weights", p.blend_weights}, {"indices", p.index_buffer}}) {
                    if (!k.valid()) continue;
                    const auto& x = fresh.scene->buffers.at(k);
                    const auto c = f.buffers.find({x.address, x.bytes});
                    std::printf("  %s %s + %llu", what, Hex(x.address).c_str(), static_cast<unsigned long long>(x.bytes));
                    if (c != f.buffers.end()) std::printf(", stamp %llu, handle %llu, piece %016llx", static_cast<unsigned long long>(c->second.stamp), static_cast<unsigned long long>(c->second.handle), static_cast<unsigned long long>(*reinterpret_cast<const u64*>(&c->second.piece)));
                    std::printf("\n");
                }
            }
            for (const json& d : game_draws) if (d[0] == object) std::printf("  the game draws it: %s\n", d.dump().substr(0, 400).c_str());
        }
        if (texel && !picture.empty() && texel_at[0] < N && texel_at[1] < N) {
            const std::size_t k = std::size_t{texel_at[1]} * N + texel_at[0];
            std::printf("%s texel %u,%u: ours %.6f, the game's %.6f\n", at.c_str(), texel_at[0], texel_at[1], double(picture[k]), double(reference[k]));
            ViewFacts less = v;
            float front = picture[k];
            for (u32 layer = 0; layer < 6 && front < 1.f; ++layer) {
                OfflineView now;
                if (!now.Make(less).empty()) break;
                std::set<u64> tried;
                bool found = false;
                for (const Packet& p : now.schedule->pass.packets) {
                    const ObjectFact o = less.objects[now.scene->ObjectOf(p.instance)];
                    if (!tried.insert(o.id).second) continue;
                    if (o.group == 0 && o.component) { // (its box, as the live check places it)
                        std::array<float, 4> b{1e9f, 1e9f, -1e9f, -1e9f};
                        for (u32 c = 0; c < 8; ++c) {
                            const float x = o.box[(c & 1) != 0 ? 4 : 0], y = o.box[(c & 2) != 0 ? 5 : 1], z = o.box[(c & 4) != 0 ? 6 : 2];
                            const auto clip = [&](std::size_t q) { return x * v.clip_from_world[q] + y * v.clip_from_world[4 + q] + z * v.clip_from_world[8 + q] + v.clip_from_world[12 + q]; };
                            const float px = (clip(0) / clip(3) * .5f + .5f) * N, py = (.5f - clip(1) / clip(3) * .5f) * N;
                            b = {std::min(b[0], px), std::min(b[1], py), std::max(b[2], px), std::max(b[3], py)};
                        }
                        if (clip_free(b) && (texel_at[0] + 2.f < b[0] || texel_at[0] > b[2] + 2.f || texel_at[1] + 2.f < b[1] || texel_at[1] > b[3] + 2.f)) continue;
                    }
                    ViewFacts one = less;
                    std::erase_if(one.objects, [&](const ObjectFact& x) { return x.id == o.id; });
                    OfflineView without;
                    if (!without.Make(one).empty()) continue;
                    const auto h = device.Draw(set, f, without, *without.scene, why);
                    if (h.empty() || h[k] == front) continue;
                    if (layer == 0) std::printf("  its absence changes %llu texels\n", static_cast<unsigned long long>(CompareDepth(h, picture, N, 1.f).differing));
                    std::printf("  layer %u: depth %.6f, object %s model %s path %u group %s flags %x sections %zu first_packet_cutout %d first_packet_skinned %d may_skip %d component %d, box %.2f %.2f %.2f .. %.2f %.2f %.2f, behind it %.6f, vertices %s\n", layer, double(front), Hex(o.id).c_str(), Hex(o.model).c_str(), o.path, Hex(o.group).c_str(), o.flags,
                                o.sections.size(), int(p.alpha_texture.valid()), int(p.posed), int(o.may_skip), int(o.component), double(o.box[0]), double(o.box[1]), double(o.box[2]), double(o.box[4]), double(o.box[5]), double(o.box[6]), double(h[k]), Hex(v.models.contains(o.model) ? v.models.at(o.model).vertices.address : 0).c_str());
                    // The first packet is not necessarily the section
                    // covering this texel. Keep the other sections in place.
                    if (layer == 0) {
                        const Pass& all = now.schedule->pass;
                        bool located = false;
                        for (std::size_t j=0; j<all.packets.size(); ++j) {
                            const auto& q = all.packets[j];
                            if (q.instance != p.instance) continue;
                            Pass reduced = all;
                            reduced.packets.erase(reduced.packets.begin()+j);
                            OfflineView trial;
                            if (!trial.Finish(std::move(reduced), *now.scene).empty()) continue;
                            const auto image = device.Draw(set, f, trial, *now.scene, why);
                            if (image.empty() || image[k] == front) continue;
                            located = true;
                            std::printf("  contributing packet %zu section %u first %u count %u cutout %d posed %d material %s without %.9f changed %llu\n",
                                j, q.section, q.first_index, q.index_count, int(q.alpha_texture.valid()), int(q.posed),
                                Hex(o.sections.at(q.section).material).c_str(), double(image[k]),
                                static_cast<unsigned long long>(CompareDepth(image, picture, N, 1.f).differing));
                        }
                        if (!located) std::puts("  no individual packet identified");
                    }
                    front = h[k], less = std::move(one), found = true;
                    break;
                }
                if (!found) { std::printf("  layer %u: depth %.6f, no single object\n", layer, double(front)); break; }
            }
        }
        // what the culling leaves out must show nowhere, however often it measures
        if (probe_runs != 0 && !picture.empty()) {
            HiddenSections hidden;
            Pass pass;
            HiddenSections::Outcome o;
            for (u32 n = 0; n < 64 && o.measure == 0; ++n) pass = fresh.schedule->pass, o = hidden.Apply(pass, true);
            std::vector<std::string> names;
            std::vector<u32> never(o.probes), count(o.probes), most(o.probes);
            names.resize(o.probes);
            for (const Packet& p : pass.packets) if (p.probe != 0) names[p.probe - 1] = Hex(v.objects[fresh.scene->ObjectOf(p.instance)].id) + " section " + std::to_string(p.section) + (p.alpha_texture.valid() ? " cutout" : "");
            OfflineView measuring;
            if (g_totals.Check("a measuring pass", o.measure != 0 && o.probes != 0 && measuring.Finish(Pass{pass}, *fresh.scene).empty(), at)) {
                const auto [r, pool] = device.d.device.createQueryPool({.queryType = vk::QueryType::eOcclusion, .queryCount = o.probes});
                device.probes = pool, device.probe_count = o.probes;
                u32 wrong = 0;
                std::map<u32, u32> sizes;
                for (u32 run = 0; run < probe_runs; ++run) {
                    const auto same = device.Draw(set, f, measuring, *fresh.scene, why);
                    std::vector<u32> samples(o.probes);
                    headless::Vk(device.d.device.getQueryPoolResults(pool, 0, o.probes, samples.size() * 4, samples.data(), 4, vk::QueryResultFlagBits::eWait));
                    if (run == 0) g_totals.Check("a measuring pass draws the same picture", same == picture, at);
                    u32 none = 0;
                    for (u32 i = 0; i < o.probes; ++i) never[i] += samples[i] == 0, none += samples[i] == 0, most[i] = std::max(most[i], samples[i]);
                    ++sizes[none];
                    // without them
                    Pass left = fresh.schedule->pass;
                    std::set<std::pair<u64, u32>> gone;
                    for (const Packet& p : pass.packets) if (p.probe != 0 && samples[p.probe - 1] == 0) gone.insert({p.instance.index, p.section});
                    std::erase_if(left.packets, [&](const Packet& p) { return gone.contains({p.instance.index, p.section}); });
                    OfflineView rest;
                    device.probes = vk::QueryPool{};
                    const auto after = rest.Finish(std::move(left), *fresh.scene).empty() ? device.Draw(set, f, rest, *fresh.scene, why) : std::vector<float>{};
                    device.probes = pool;
                    const u64 lost = after.empty() ? ~0ull : CompareDepth(after, picture, N, 1.f).differing;
                    if (lost != 0 && ++wrong <= 5) std::printf("  run %u: %u left out, %llu texels wrong\n", run, none, static_cast<unsigned long long>(lost));
                }
                device.probes = vk::QueryPool{}, device.d.device.destroyQueryPool(pool);
                std::printf("%s: %u sections measured %u times; left out:", at.c_str(), o.probes, probe_runs);
                for (const auto& [n, times] : sizes) std::printf(" %u (%u times)", n, times);
                std::printf("\n");
                for (u32 i = 0; i < o.probes; ++i) {
                    if ((never[i] != 0 && never[i] != probe_runs) || (most[i] != 0 && most[i] <= 4)) std::printf("  probe %u, %s: no sample in %u of %u, at most %u samples\n", i + 1, names[i].c_str(), never[i], probe_runs, most[i]);
                }
                g_totals.Check("what the culling leaves out shows nowhere", wrong == 0, at + ": " + std::to_string(wrong) + " of " + std::to_string(probe_runs));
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
            // the largest piece the light sees at all: the one whose absence changes our own picture (the second light's largest one stands behind others). What is
            // checked below is that the comparison with the game's picture notices it
            std::vector<const Packet*> by_size;
            for (const Packet& p : fresh.schedule->pass.packets) by_size.push_back(&p);
            std::stable_sort(by_size.begin(), by_size.end(), [](const Packet* x, const Packet* y) { return x->index_count > y->index_count; });
            const Packet* seen_one = by_size.front();
            std::vector<float> hole;
            for (std::size_t i = 0, found = 0; i < std::min<std::size_t>(by_size.size(), 60) && found < (pieces ? 60u : 1u); ++i) {
                ViewFacts less = v;
                less.objects.erase(less.objects.begin() + static_cast<std::ptrdiff_t>(fresh.scene->ObjectOf(by_size[i]->instance)));
                OfflineView without;
                if (!without.Make(less).empty()) continue;
                auto h = device.Draw(set, f, without, *without.scene, why);
                const u64 n = h.empty() ? 0 : CompareDepth(h, picture, N, 1.f).differing;
                if (pieces) std::printf("  piece %zu: %u indices, its object's absence changes %llu texels\n", i, by_size[i]->index_count, static_cast<unsigned long long>(n));
                if (n != 0 && found++ == 0) seen_one = by_size[i], hole = std::move(h), std::printf("%s: the controls use piece %zu by size, object of %llu texels\n", at.c_str(), i, static_cast<unsigned long long>(n));
            }
            const Packet& most = *seen_one;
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
