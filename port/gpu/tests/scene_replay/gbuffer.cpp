// SPDX-License-Identifier: GPL-2.0-or-later
// The G-buffer of every captured frame, drawn again without the game.
//   gbuffer DATASET [--cpu] [--frames A-B] [--import] [--oracle-only] [--texels FILE] [--probe X,Y]
// --oracle-only: the game's draws alone (for a private copy with a changed input, tests/m4/ties.py and consumer.py). --texels FILE: every texel they leave other
// than the game's targets (frame, pass, x, y, the planes as bits: five colours, depth, stencil). --probe X,Y: that texel of theirs and of the game's, every plane.
// Oracle: the game's own draws, as its backend bound them, through our encoder. They must give the game's targets bit for bit: only then does the capture hold
// everything the pass reads, and only then is a difference of our own plan the plan's.
// Ours: the capture's memory at its own addresses -> geometry_live/reader -> facts -> scene -> our selection and plan. Held against the game's draws one by
// one (which, in which order, with which bindings, every constant word), then drawn over the same targets. Nothing of the game's draws goes into ours.
#include <cmath>
#include <set>
#include "content.h"
#include "render_core/takeover.h"
#include "geometry_live/runs.h"
#include "geometry_live/gpu.h"
#include "geometry_live/plan.h"
#include "geometry_live/verdict.h"
#include "geometry_live/reader.h"
#include "shadow_live/reader.h"
#include "render_core/image_diff.h"
#include "scene_replay/guest.h"
#include "recompiled.h"
#include "verdicts.h"
#include "accesses.h"

using namespace geometry;
using namespace geometry::live;
using dataset::json;
namespace {
struct Totals {
    std::map<std::string, std::array<u64, 2>> n; ///< check -> held, failed
    bool Check(const std::string& what, bool good, const std::string& detail = {}) {
        ++n[what][good ? 0 : 1];
        if (!good) std::printf("FAIL %s%s%s\n", what.c_str(), detail.empty() ? "" : ": ", detail.c_str());
        return good;
    }
    [[nodiscard]] u64 Failed() const {
        u64 f = 0;
        for (const auto& [k, v] : n) f += v[1];
        return f;
    }
} g_totals;

using Library = Recompiled;

// ----- targets
constexpr u32 ColourCount = Colours;
struct Shot { std::array<std::vector<u8>, ColourCount> colour; std::vector<u8> depth, stencil; };
class Device : public dataset::Content {
public:
    Gpu gpu;
    u32 width{}, height{};
    bool Open(headless::Pick pick) {
        d.Open(pick, true, headless::Programs::Materials);
        const auto p = d.gpu.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
        return gpu.Make(d.device, p.maxSubgroupSize >= 64 && (p.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eFragment)) == nullptr;
    }
    /// The five colour targets and the depth of a snapshot
    static std::array<const json*, ColourCount + 1> Views(const json& snapshot) { return {&snapshot[0], &snapshot[1], &snapshot[2], &snapshot[3], &snapshot[4], &snapshot[7]}; }
    static Shot Take(const dataset::Set& set, const json& snapshot) {
        Shot s;
        const auto v = Views(snapshot);
        for (u32 i = 0; i < ColourCount; ++i) s.colour[i] = set.Bytes(dataset::Set::Of((*v[i])["piece"]));
        const auto d = set.Bytes(dataset::Set::Of((*v[ColourCount])["piece"]));
        const std::size_t n = std::size_t{(*v[ColourCount])["size"][0]} * std::size_t{(*v[ColourCount])["size"][1]};
        s.depth.assign(d.begin(), d.begin() + n * 4), s.stencil.assign(d.end() - n, d.end());
        return s;
    }
    void MakeTargets(const json& snapshot) {
        if (targets_[0].image) return;
        const auto v = Views(snapshot);
        width = (*v[0])["size"][0], height = (*v[0])["size"][1];
        for (u32 i = 0; i <= ColourCount; ++i) {
            const auto f = static_cast<vk::Format>((*v[i])["format"].get<u32>());
            const bool depth = i == ColourCount;
            const auto aspect = depth ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eColor};
            ImageBinding& t = targets_[i];
            t.image = d.MakeImage({.imageType = vk::ImageType::e2D, .format = f, .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
                                   .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst | (depth ? vk::ImageUsageFlagBits::eDepthStencilAttachment : vk::ImageUsageFlagBits::eColorAttachment)});
            t.view = headless::Vk(d.device.createImageView({.image = t.image, .viewType = vk::ImageViewType::e2D, .format = f, .subresourceRange = {aspect, 0, 1, 0, 1}}));
            d.Run([&](vk::CommandBuffer cb) { headless::Device::ToGeneral(cb, t.image, {aspect, 0, 1, 0, 1}); });
        }
        if (!host_.Make(d.vma, u64{width} * height * 32, render::gpu::HostBuffer::For::Writing) || !back_.Make(d.vma, u64{width} * height * 32, render::gpu::HostBuffer::For::Reading)) std::puts("FAIL no memory"), std::exit(1);
    }
    [[nodiscard]] const ImageBinding& Target(u32 i) const { return targets_[i]; }
    /// `unit` over `before`; what the targets hold then
    Shot Draw(const Shot& before, std::span<const Command> unit, const Bindings& b, u32& left_out) {
        std::array<vk::BufferImageCopy, ColourCount + 2> at;
        u64 used = 0;
        const auto part = [&](u32 i) -> const std::vector<u8>& { return i < ColourCount ? before.colour[i] : i == ColourCount ? before.depth : before.stencil; };
        for (u32 i = 0; i < at.size(); ++i) {
            const auto aspect = i < ColourCount ? vk::ImageAspectFlagBits::eColor : i == ColourCount ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eStencil;
            at[i] = {.bufferOffset = used, .imageSubresource = {aspect, 0, 0, 1}, .imageExtent = {width, height, 1}};
            std::memcpy(host_.As<u8>() + used, part(i).data(), part(i).size());
            used += (part(i).size() + 15) & ~std::size_t{15};
        }
        d.Run([&](vk::CommandBuffer cb) {
            for (u32 i = 0; i < at.size(); ++i) cb.copyBufferToImage(host_.Handle(), targets_[std::min(i, ColourCount)].image, vk::ImageLayout::eGeneral, at[i]);
            headless::Device::Everything(cb);
            left_out = gpu.Encode(cb, unit, b);
            headless::Device::Everything(cb);
            for (u32 i = 0; i < at.size(); ++i) cb.copyImageToBuffer(targets_[std::min(i, ColourCount)].image, vk::ImageLayout::eGeneral, back_.Handle(), at[i]);
            headless::Device::Everything(cb);
        });
        if (std::getenv("TLG_TEST_TIME") != nullptr) Time(unit, b, [&](vk::CommandBuffer cb) {
            for (u32 i = 0; i < at.size(); ++i) cb.copyBufferToImage(host_.Handle(), targets_[std::min(i, ColourCount)].image, vk::ImageLayout::eGeneral, at[i]);
        });
        Shot out;
        for (u32 i = 0; i < at.size(); ++i) {
            auto& to = i < ColourCount ? out.colour[i] : i == ColourCount ? out.depth : out.stencil;
            const u8* from = back_.As<u8>() + at[i].bufferOffset;
            to.assign(from, from + part(i).size());
        }
        return out;
    }
    /// TLG_TEST_TIME=1: the pass again and again, each time over the same targets: whole, without a texel (an empty scissor behind the first draw), and draw by draw
    void Time(std::span<const Command> unit, const Bindings& b, const std::function<void(vk::CommandBuffer)>& before) {
        constexpr u32 Rounds = 24, Most = 4000;
        const float period = d.gpu.getProperties().limits.timestampPeriod;
        const auto pool = d.device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = Most}).value;
        const auto measure = [&](int way) { // 0 whole, 1 no texels, 2 each draw
            std::vector<double> total;
            std::map<u32, std::vector<double>> each;
            std::vector<std::pair<u32, u32>> what;
            for (u32 round = 0; round < Rounds; ++round) {
                u32 n = 0;
                d.Run([&](vk::CommandBuffer cb) {
                    cb.resetQueryPool(pool, 0, Most);
                    before(cb), headless::Device::Everything(cb);
                    Bindings with = b;
                    what.clear();
                    with.behind_draw = [&](vk::CommandBuffer c, u32 program, u32 count) {
                        if (way == 1 && what.empty()) c.setScissorWithCount(vk::Rect2D{{0, 0}, {0, 0}});
                        if (way == 2 && n + 2 < Most) c.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, n++);
                        what.emplace_back(program, count);
                    };
                    cb.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, n++);
                    (void)gpu.Encode(cb, unit, with);
                    cb.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, n++);
                });
                std::vector<u64> t(n);
                (void)d.device.getQueryPoolResults(pool, 0, n, n * 8, t.data(), 8, vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
                if (round < 4) continue; // (the clock rises)
                total.push_back(static_cast<double>(t.back() - t.front()) * period / 1000);
                if (way == 2) for (u32 i = 1; i + 1 < n; ++i) each[i - 1].push_back(static_cast<double>(t[i] - t[i - 1]) * period / 1000);
            }
            const auto middle = [](std::vector<double> v) { return std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end()), v[v.size() / 2]; };
            constexpr const char* Ways[]{"whole", "no texels", "each draw stamped"};
            std::printf("TIME %-18s %7.1f us, %zu draws%s\n", Ways[way], middle(total), what.size(), b.visible != nullptr ? ", cut to the view" : "");
            if (way != 2) return;
            std::vector<std::tuple<double, u32, u32, u32>> rows;
            for (const auto& [i, v] : each) rows.emplace_back(middle(v), i, what[i].first, what[i].second);
            std::sort(rows.rbegin(), rows.rend());
            std::map<u32, std::pair<double, u32>> by;
            for (const auto& [us, i, program, count] : rows) by[program].first += us, ++by[program].second;
            for (std::size_t i = 0; i < std::min<std::size_t>(rows.size(), 14); ++i) std::printf("   draw %3u program %3u %7u indices %6.1f us\n", std::get<1>(rows[i]), std::get<2>(rows[i]), std::get<3>(rows[i]), std::get<0>(rows[i]));
            std::vector<std::tuple<double, u32, u32>> programs;
            for (const auto& [p, v] : by) programs.emplace_back(v.first, p, v.second);
            std::sort(programs.rbegin(), programs.rend());
            for (std::size_t i = 0; i < std::min<std::size_t>(programs.size(), 12); ++i) std::printf("   program %3u: %3u draws %6.1f us\n", std::get<1>(programs[i]), std::get<2>(programs[i]), std::get<0>(programs[i]));
        };
        for (const int way : {0, 1, 0, 1, 2}) measure(way);
        d.device.destroyQueryPool(pool);
    }
    /// The pass's constant blocks, in one buffer
    BufferBinding Blocks(const Pass& p, std::vector<u64>& at) {
        u64 used = 0;
        for (const auto& b : p.blocks) at.push_back(used), used += (b.bytes + 255) & ~255u;
        blocks_.emplace_back(std::make_unique<render::gpu::HostBuffer>());
        if (!blocks_.back()->Make(d.vma, std::max<u64>(used, 256), render::gpu::HostBuffer::For::Shaders)) std::puts("FAIL no memory"), std::exit(1);
        for (u32 i = 0; i < p.blocks.size(); ++i) std::memcpy(blocks_.back()->As<u8>() + at[i], p.Bytes(i).data(), p.blocks[i].bytes);
        return {blocks_.back()->Handle(), 0, used};
    }
    void DropBlocks() { blocks_.clear(); }

private:
    std::array<ImageBinding, ColourCount + 1> targets_;
    render::gpu::HostBuffer host_, back_;
    std::vector<std::unique_ptr<render::gpu::HostBuffer>> blocks_;
};

// ----- names: what a pass calls its resources
struct Names {
    ResourceTable table;
    std::map<std::pair<u64, u64>, Key> buffers;
    std::map<u64, Key> images, samplers_by;
    std::map<Key, std::pair<u64, u64>> ranges;
    std::map<Key, u64> views;
    std::vector<u64> samplers{0}; ///< number -> the engine's sampler
    std::array<Key, ColourCount + 1> targets{};
    explicit Names(FrameStamp s) : table(s) {
        for (u32 i = 0; i <= ColourCount; ++i) targets[i] = Make(1000 + i, 0, 1, true);
    }
    /// Our scene's names; `engine`: the device's fixed samplers (a number is a slot)
    Names(const geometry::live::Scene& scene, const std::array<u64, 16>& engine) : table(scene.table), samplers(engine.begin(), engine.end()) {
        for (const auto& [k, b] : scene.buffers) ranges[k] = {b.address, b.bytes};
        for (const auto& [k, v] : scene.textures) views[k] = v;
        std::copy(scene.targets.colour.begin(), scene.targets.colour.end(), targets.begin()), targets[ColourCount] = scene.targets.depth;
    }
    Key Make(u64 allocation, u64 base, u64 bytes, bool image) {
        const Key k{table.Stamp().load, next_++, 1, Kind::Resource};
        table.Set({k, 1, 1, std::make_shared<const Backing>(Backing{allocation, base, bytes, 1}), Readiness::Ready, 0, image, Provenance::Fixture});
        return k;
    }
    Key Buffer(u64 address, u64 bytes) {
        if (address == 0 || bytes == 0) return {};
        auto& k = buffers[{address, bytes}];
        if (!k.valid()) k = Make(2, address, bytes, false), ranges[k] = {address, bytes};
        return k;
    }
    Key Image(u64 view) {
        if (view == 0) return {};
        auto& k = images[view];
        if (!k.valid()) k = Make(1u << 20 | view, 0, 1, true), views[k] = view;
        return k;
    }
    u32 Sampler(u64 engine) {
        const auto it = std::find(samplers.begin(), samplers.end(), engine);
        return it != samplers.end() ? static_cast<u32>(it - samplers.begin()) : (samplers.push_back(engine), static_cast<u32>(samplers.size() - 1));
    }

private:
    u32 next_{};
};

/// The game's draws of one of its passes as packets
std::optional<Pass> Tapped(const dataset::Set& set, const Library& library, const json& text, Names& names, bool colour, std::string& why) {
    Pass p;
    p.stamp = names.table.Stamp(), p.depth = names.targets[ColourCount];
    if (colour) std::copy_n(names.targets.begin(), ColourCount, p.colour.begin());
    std::map<std::string, u32> blocks;
    for (const json& d : text["draws"]) {
        const u32 program = d["program"];
        if (why = library.Unknown(program); !why.empty()) return std::nullopt;
        const json& s = text["states"][d["state"].get<std::size_t>()];
        const json depth = json::array({true, true, true, false, 3, false}), stencil = json::array({true, true, false}), ops = json::array({0, 2, 0, 7});
        if (s["depth"] != depth || s["stencil"] != stencil || s["front"] != ops || s["back"] != ops || s["bias"][0] != false || s["discard"] != false || s["viewports"] != 1 || s["front_face"] != 1 || s["clip_disabled"] != false ||
            s["viewport"] != json::array({0.0, s["scissor"][3].get<double>(), s["scissor"][2].get<double>(), -s["scissor"][3].get<double>(), 0.0, 1.0}))
            return why = "a state we do not know: " + s.dump(), std::nullopt;
        p.width = s["scissor"][2], p.height = s["scissor"][3];
        Packet x;
        x.program = program;
        x.raster = {s["cull"] == 2 ? Cull::Back : Cull::None, s["reference"][0], s["write_mask"][0]};
        x.buffers_at = p.buffers.size(), x.images_at = p.images.size(), x.samplers_at = p.samplers.size();
        for (const char* stage : {"vs", "ps"}) {
            if (!d.contains(stage)) continue;
            for (const json& b : d[stage]["buffers"]) {
                Bound r;
                if (b[0] == "constants") {
                    const auto [it, fresh] = blocks.try_emplace(b[4], 0);
                    if (fresh) it->second = p.Add(set.Bytes(dataset::Set::Of(b[4])));
                    r.from = Bound::From::Block, r.block = it->second;
                } else if (b[0] == "view") r.from = Bound::From::Resource, r.resource = names.Buffer(b[2], b[3]);
                p.buffers.push_back(r);
            }
            for (const json& i : d[stage]["images"]) p.images.push_back(names.Image(i[1]));
            for (const json& i : d[stage]["samplers"]) p.samplers.push_back(names.Sampler(i));
        }
        x.buffer_count = p.buffers.size() - x.buffers_at, x.image_count = p.images.size() - x.images_at, x.sampler_count = p.samplers.size() - x.samplers_at;
        if (d["instances"] != 1 || d["first_vertex"] != 0 || d["submitted"] != true || !d.contains("index") || d["index"][6] != 57) return why = "a draw we do not know", std::nullopt;
        x.indices = names.Buffer(d["index"][1], d["index"][2]);
        if (d["kind"] == 2) x.args = names.Buffer(d["args"][1], d["args"][2]), x.args_offset = d["args"][3];
        else x.index_count = d["a"][0], x.first_index = d["a"][1];
        p.packets.push_back(x);
    }
    return p;
}
class Units final : public CommandSink {
public:
    std::vector<Command> all;
    bool Submit(std::vector<Command>&& unit) override { return all = std::move(unit), true; }
};
/// TLG_TEST_RUNS=1: what the next Run is cut to (render_core/triangle_runs.h), null otherwise
const render::runs::Visible* g_visible = nullptr;
/// A pass over `before`: compiled, recorded in spans, committed once, drawn
std::optional<Shot> Run(const dataset::Set& set, const dataset::Frame& f, const Library& library, Device& device, const Names& names, Pass pass, const json& samplers, const Shot& before, std::string& why) {
    for (const Packet& p : pass.packets) if (!device.gpu.Has(p.program)) if (const char* no = device.gpu.AddProgram(p.program, library.Code(p.program)); no != nullptr) return why = no, std::nullopt;
    auto compiled = Compile(std::move(pass), names.table, 1, {});
    if (!ok(compiled)) return why = std::string{"refused: "} + CodeName(std::get<Refusal>(compiled).code) + " " + std::get<Refusal>(compiled).detail, std::nullopt;
    const Schedule s = std::get<Schedule>(compiled);
    Unit unit{s};
    for (u32 i = static_cast<u32>(s->spans.size()); i-- > 0;) { // (any order)
        auto c = RecordSpan(s, i);
        if (!ok(c) || unit.Deliver(std::move(std::get<Chunk>(c)))) return why = "a span", std::nullopt;
    }
    if (std::getenv("TLG_TEST_TIME") != nullptr) for (const Packet& p : s->pass.packets) if (p.args.valid()) { // (what an indirect draw holds)
        const auto c = f.buffers.find({names.ranges.at(p.args).first, names.ranges.at(p.args).second});
        if (c == f.buffers.end() || !c->second.piece.valid()) continue;
        const auto bytes = set.Bytes(c->second.piece);
        u32 w[5]{};
        if (p.args_offset + sizeof w <= bytes.size()) std::memcpy(w, bytes.data() + p.args_offset, sizeof w);
        const auto name = library.Name(p.program);
        std::printf("ARGS program %u (%llx/%llx): %u indices, %u instances, first %u, base %u, first instance %u: %u triangles\n", p.program, (unsigned long long)name.vertex, (unsigned long long)name.pixel, w[0], w[1], w[2], w[3], w[4], w[0] / 3 * w[1]);
    }
    Units out;
    if (unit.Commit(out, {s->pass.stamp.load, s->pass.depth})) return why = "the commit", std::nullopt;
    std::vector<u64> at;
    const BufferBinding blocks = device.Blocks(s->pass, at);
    std::map<u64, vk::Sampler> made;
    for (const json& x : samplers) if (!x[1].is_null()) made[x[0]] = device.Sampler(x[1]);
    std::string missing;
    const Bindings b{.buffer = [&](const Key& k) -> std::optional<BufferBinding> {
                         const auto& [address, bytes] = names.ranges.at(k);
                         const auto c = f.buffers.find({address, bytes});
                         if (c == f.buffers.end() || !c->second.piece.valid()) return missing = " buffer " + std::to_string(address) + "+" + std::to_string(bytes), std::nullopt;
                         return device.Buffer(set, c->second.piece);
                     },
                     .block = [&](u32 i) { return BufferBinding{blocks.buffer, at[i], s->pass.blocks[i].bytes}; },
                     .image = [&](const Key& k) -> std::optional<ImageBinding> {
                         for (u32 i = 0; i <= ColourCount; ++i) if (names.targets[i] == k) return device.Target(i);
                         const auto t = f.textures.find(names.views.at(k));
                         auto r = t != f.textures.end() ? device.Texture(set, t->second) : std::nullopt;
                         if (!r) missing = " view " + std::to_string(names.views.at(k));
                         return r;
                     },
                     .sampler = [&](u32 n) { const auto it = made.find(names.samplers[n]); return it != made.end() ? it->second : vk::Sampler{}; },
                     .visible = g_visible};
    if (!device.gpu.Resolves(*s, b, why)) return why += missing, std::nullopt;
    u32 left_out = 0;
    Shot shot = device.Draw(before, out.all, b, left_out);
    device.DropBlocks();
    if (left_out != 0) return why = std::to_string(left_out) + " draws left out", std::nullopt;
    return shot;
}
constexpr const char* TargetNames[] = {"surface", "normal", "material a", "material b", "velocity"};
/// Every target, by its bits
bool Same(const std::string& what, const std::string& at, const Shot& ours, const Shot& game, u32 width, bool colour) {
    std::string bad;
    const auto one = [&](const char* name, const std::vector<u8>& a, const std::vector<u8>& b, u32 bytes) {
        const auto d = CompareTexels(a, b, width, bytes);
        if (!d) bad += std::string{" "} + name + " another size;";
        else if (d->differing != 0) bad += std::string{" "} + name + " " + std::to_string(d->differing) + " texels in " + std::to_string(d->x0) + "," + std::to_string(d->y0) + ".." + std::to_string(d->x1) + "," + std::to_string(d->y1) + ";";
    };
    if (colour) for (u32 i = 0; i < ColourCount; ++i) one(TargetNames[i], ours.colour[i], game.colour[i], 4);
    one("depth", ours.depth, game.depth, 4), one("stencil", ours.stencil, game.stencil, 1);
    return g_totals.Check(what, bad.empty(), at + bad);
}

// ----- ours beside the game's
struct Line { ///< a draw in names both sides know
    std::pair<u64, u64> indices{}, args{};
    u64 args_at{};
    u32 first{}, count{};
    ProgramName program;
    auto operator<=>(const Line&) const = default;
};
Line LineOf(const Packet& p, const Names& n, const Library& l) {
    return {n.ranges.at(p.indices), p.args.valid() ? n.ranges.at(p.args) : std::pair<u64, u64>{}, p.args_offset, p.first_index, p.index_count, l.Name(p.program)};
}
std::string Hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return b;
}
std::string Text(const Line& l) {
    return Hex(l.program.vertex) + "/" + Hex(l.program.pixel) + (l.args.first != 0 ? " args " + Hex(l.args.first) + "+" + std::to_string(l.args_at) : " indices " + Hex(l.indices.first) + " " + std::to_string(l.first) + "+" + std::to_string(l.count));
}
struct WordStats { u64 blocks{}, differing{}; std::map<u32, std::pair<u64, u32>> words; }; ///< byte offset -> how often, largest distance in representable floats
std::map<u32, WordStats> g_words;
u32 Steps(u32 a, u32 b) {
    const auto line = [](u32 x) { return (x >> 31) != 0 ? -static_cast<s64>(x & 0x7fffffff) : static_cast<s64>(x); };
    return static_cast<u32>(std::min<s64>(std::abs(line(a) - line(b)), 0xffffffffll));
}
/// Which draws, and everything bound to each
void Compare(const std::string& pass, const std::string& at, const Pass& ours, const Names& mine, const Pass& game, const Names& its, const Library& library) {
    std::vector<Line> a, b;
    std::map<Line, std::vector<u32>> where;
    for (const Packet& p : ours.packets) a.push_back(LineOf(p, mine, library));
    for (u32 i = 0; i < game.packets.size(); ++i) b.push_back(LineOf(game.packets[i], its, library)), where[b.back()].push_back(i);
    std::map<Line, int> n;
    for (const Line& l : a) ++n[l];
    for (const Line& l : b) --n[l];
    std::string bad;
    for (const auto& [l, c] : n) if (c != 0 && bad.size() < 600) bad += (c > 0 ? "\n     only ours: " : "\n     only the game's: ") + Text(l);
    g_totals.Check("ours: " + pass + ": the game's draws, every one and no other", std::all_of(n.begin(), n.end(), [](const auto& x) { return x.second == 0; }), at + ", " + std::to_string(a.size()) + " and " + std::to_string(b.size()) + bad);
    std::map<Line, u32> used;
    bad.clear();
    u64 wrong = 0;
    const auto say = [&](const std::string& t) { if (++wrong <= 6) bad += "\n     " + t; };
    for (u32 i = 0; i < ours.packets.size(); ++i) {
        const auto it = where.find(a[i]);
        if (it == where.end() || used[a[i]] >= it->second.size()) continue;
        const Packet &p = ours.packets[i], &q = game.packets[it->second[used[a[i]]++]];
        const std::vector<BufferSlot> slots = [&] {
            const json& j = library.programs[q.program];
            std::vector<BufferSlot> v;
            for (const char* s : {"vs", "ps"}) if (j.contains(s)) for (const json& x : j[s]["buffers"]) v.push_back({x[0] == 0 ? x[1] == 3 ? BufferKind::Constants : BufferKind::Stream : BufferKind::Unused, x[2]});
            return v;
        }();
        if (!(p.raster == q.raster)) say("state: " + Text(a[i]) + ": " + std::to_string(p.raster.stencil_reference) + "/" + std::to_string(p.raster.stencil_write) + " cull " + std::to_string(int(p.raster.cull)) + ", the game's " + std::to_string(q.raster.stencil_reference) + "/" +
                                         std::to_string(q.raster.stencil_write) + " cull " + std::to_string(int(q.raster.cull)));
        if (p.buffer_count != q.buffer_count || p.image_count != q.image_count || p.sampler_count != q.sampler_count) { say("other bindings: " + Text(a[i])); continue; }
        for (u32 k = 0; k < p.buffer_count; ++k) {
            const Bound &x = ours.buffers[p.buffers_at + k], &y = game.buffers[q.buffers_at + k];
            const std::string slot = (slots[k].kind == BufferKind::Constants ? " b" : " t") + std::to_string(slots[k].slot);
            if (x.from != y.from) { say("another kind of buffer: " + Text(a[i]) + slot); continue; }
            if (x.from == Bound::From::Resource && mine.ranges.at(x.resource) != its.ranges.at(y.resource))
                say("buffer: " + Text(a[i]) + slot + " " + Hex(mine.ranges.at(x.resource).first) + "+" + std::to_string(mine.ranges.at(x.resource).second) + ", the game's " + Hex(its.ranges.at(y.resource).first) + "+" + std::to_string(its.ranges.at(y.resource).second));
            if (x.from != Bound::From::Block) continue;
            const auto s = ours.Bytes(x.block), t = game.Bytes(y.block);
            WordStats& w = g_words[slots[k].slot];
            ++w.blocks;
            if (s.size() != t.size()) { say("constants of another size: " + Text(a[i]) + slot + " " + std::to_string(s.size()) + ", the game's " + std::to_string(t.size())); continue; }
            bool differs = false;
            for (u32 o = 0; o + 4 <= s.size(); o += 4) {
                u32 u, v;
                std::memcpy(&u, s.data() + o, 4), std::memcpy(&v, t.data() + o, 4);
                if (u == v) continue;
                differs = true;
                auto& e = w.words[o];
                ++e.first, e.second = std::max(e.second, Steps(u, v));
            }
            w.differing += differs;
        }
        for (u32 k = 0; k < p.image_count; ++k)
            if (const u64 x = mine.views.at(ours.images[p.images_at + k]), y = its.views.at(game.images[q.images_at + k]); x != y) say("texture: " + Text(a[i]) + " image " + std::to_string(k) + " " + std::to_string(x) + ", the game's " + std::to_string(y));
        for (u32 k = 0; k < p.sampler_count; ++k) if (mine.samplers[ours.samplers[p.samplers_at + k]] != its.samplers[game.samplers[q.samplers_at + k]]) say("sampler: " + Text(a[i]) + " " + std::to_string(k));
    }
    g_totals.Check("ours: " + pass + ": buffers, textures, samplers and state of every draw", wrong == 0, at + ", " + std::to_string(wrong) + " differ" + bad);
    u64 moved = 0;
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) moved += !(a[i] == b[i]);
    std::printf("%s %s: %zu draws, %llu at another place in the order than the game's\n", at.c_str(), pass.c_str(), a.size(), static_cast<unsigned long long>(moved));
}

static u32 g_bench = 0;
// ----- the frame as our reader saw it
struct Reading { Facts facts, lean; /* what the live reader takes: one look behind the batches, details of seen bodies only */ std::vector<Core::GeometryLive::RingNow> rings; bool same_clusters{}; std::optional<Refusal> unread;
                 std::map<u64, SurfaceFact> later; /* the surfaces as they are behind the pass */ std::vector<u64> selection; std::array<u64, 16> samplers{}; std::string missing; bool whole{};
                 std::map<u64, std::set<u32>> filed; /* the engine's batches: object -> the view lists they are in */ std::vector<u64> main_order; std::vector<std::tuple<u64,u32,u32,u64>> sorted; std::string unfiled; };
void Read(const dataset::Set& set, replay::Mapped& memory, std::map<u64, Reading>& out) {
    std::map<u64, std::pair<const dataset::Frame*, int>> at;
    for (const dataset::Frame& f : set.passes) {
        for (const dataset::Frame& s : set.frames) if (s.Number() == f.Number()) at[dataset::Set::Order(s.line)] = {&f, 0};
        at[dataset::Set::Order(f.line, "memory_batches")] = {&f, 1}, at[dataset::Set::Order(f.line, "memory_pass")] = {&f, 2};
    }
    if (const std::string why = memory.Put(set.Runs(set.about["base"]["runs"]), set.pieces); !why.empty()) std::printf("FAIL memory: %s\n", why.c_str()), std::exit(1);
    for (const auto& [order, runs] : set.memory) {
        if (const std::string why = memory.Put(set.Runs(runs), set.pieces); !why.empty()) std::printf("FAIL memory: %s\n", why.c_str()), std::exit(1);
        const auto it = at.find(order);
        if (it == at.end()) continue;
        const json& line = it->second.first->line;
        Reading& r = out[it->second.first->Number()];
        const auto no = memory.Guarded([&] {
            using namespace Core::GeometryLive;
            if (it->second.second == 0) {
                r.facts.frame = it->second.first->Number() + 1;
                ReadAtCull(line["scene"], line["view"], r.facts);
                r.selection = Core::ShadowLive::ReadEngineSelection(line["view"]);
            } else if (it->second.second == 1) {
                ReadAtBatches(line["frame_view"], r.facts);
                u32 seen = 0;
                r.lean.frame = r.facts.frame, r.unread = ReadFrame(line["scene"], line["view"], line["frame_view"], r.lean, seen);
                if (!r.unread) {
                    const auto a = ResolveColours(r.lean, 0), b = ResolveColours(r.lean, 1);
                    const auto compared = a.compared + b.compared;
                    std::printf("gb-colour held out: %u compared, %u different, %u unavailable, %u cache checks\n",
                                compared, a.different + b.different, a.unresolved + b.unresolved, a.cache_hits + b.cache_hits);
                    g_totals.Check("colour choices from disjoint primitives", compared > 0 && a.different + b.different == 0,
                                   "frame " + std::to_string(r.lean.frame));
                }
            } else {
                r.same_clusters = ReadRings(r.lean.clusters, r.rings);
                ReadAtPass(r.facts), r.samplers = ReadSamplers(line["rd"]), r.whole = true;
            }
        });
        if (!no && it->second.second == 2) {
            // Diagnostics only. An unavailable *later* version cannot explain
            // any difference. VersionsOfTheGame still rejects every differing
            // constant that lacks a byte-exact late match. Keep the published
            // read and all seven picture checks mandatory.
            for (const auto& entry : r.facts.surfaces) {
                SurfaceFact late;
                const auto absent = memory.Guarded([&] { late = Core::GeometryLive::ReadSurfaceNow(entry.first); });
                if (absent) {
                    std::printf("frame %llu optional late material %s unavailable at %s\n",
                                static_cast<unsigned long long>(it->second.first->Number()), Hex(entry.first).c_str(), Hex(*absent).c_str());
                } else r.later.emplace(entry.first, std::move(late));
            }
        }
        if (it->second.second == 1 && g_bench != 0) { // --bench N: the live reading alone, warm
            using namespace Core::GeometryLive;
            Facts f;
            f.frame = 1;
            std::vector<Core::ShadowLive::Signature> states;
            std::vector<u64> sweep(48u << 17, 1); // 48 MB: more than every cache
            for (const bool cold : {false, true}) {
                std::array<std::vector<double>, 2> took;
                u64 sum = 0;
                (void)memory.Guarded([&] {
                    for (u32 i = 0; i < g_bench; ++i) {
                        if (cold) for (std::size_t k = 0; k < sweep.size(); k += 8) sum += ++sweep[k];
                        u32 seen = 0;
                        const auto t0 = std::chrono::steady_clock::now();
                        (void)ReadFirst(line["scene"], line["view"], f, seen);
                        const auto t1 = std::chrono::steady_clock::now();
                        ReadBodies(f, &states);
                        const auto t2 = std::chrono::steady_clock::now();
                        const auto us = [](auto a, auto b) { return std::chrono::duration<double, std::micro>(b - a).count(); };
                        took[0].push_back(us(t0, t1)), took[1].push_back(us(t1, t2));
                    }
                });
                for (auto& v : took) std::ranges::sort(v);
                std::printf("bench %s: heads and sections %.0f us, bodies %.0f us (medians)%s\n", cold ? "cold" : "warm", took[0][took[0].size() / 2], took[1][took[1].size() / 2], sum == 1 ? " " : "");
            }
        }
        if (it->second.second == 1) {
            const u64 record = line["frame_view"];
            for (const u32 list : {0x478u, 0x610u, 0x628u, 0x640u, 0x6b8u, 0x6d0u, 0x6e8u, 0x700u, 0x718u, 0x760u, 0x778u}) {
                const auto lost = memory.Guarded([&] {
                    for (u32 i = 0, n = *reinterpret_cast<const u32*>(record + list + 8); i < n; ++i) {
                        const u64 head = reinterpret_cast<const u64*>(*reinterpret_cast<const u64*>(record + list))[i], object = *reinterpret_cast<const u64*>(head + 0x70);
                        r.filed[object].insert(list);
                        if (list==0x760 && std::getenv("TLG_TEST_FORWARD_DEPTH")) {
                            using Core::NativeGuest::R;
                            const u64 group=R<u64>(head+0x58);
                            r.sorted.emplace_back(object,R<u32>(group+0x10),3*R<u32>(group+0x14),R<u64>(group+0x18));
                        }
                        if (list == 0x478) r.main_order.push_back(object);
                    }
                });
                if (lost) r.unfiled += " " + Hex(list);
            }
        }
        if (no) r.missing = "moment " + std::to_string(it->second.second) + (r.whole ? " late materials wanted " : " wanted ") + Hex(*no);
    }
}
} // namespace

// ----- our passes of one frame
struct Ours {
    const Reading& r;
    geometry::live::Scene scene;
    Selection seen;
    std::optional<Passes> passes;
    std::string refused;
    bool Refused(const Refusal& x) {
        refused = std::string{CodeName(x.code)} + " " + x.detail + (scene.bodies.contains(x.subject) ? " body " + Hex(scene.bodies.at(x.subject)) : "");
        return false;
    }
    bool Scene(const Catalogue& numbers, u32 width, u32 height) {
        if (const auto bad = Import(r.facts, numbers, width, height, scene)) return Refused(*bad);
        auto s = Select(scene.frame, r.facts.camera, 0);
        if (!ok(s)) return Refused(std::get<Refusal>(s));
        return seen = std::move(std::get<Selection>(s)), true;
    }
    bool Make(std::span<const ProgramRec> records, const Camera& camera) {
        auto p = Plan(scene.frame, camera, seen, records, scene.targets);
        if (!ok(p)) return passes.reset(), Refused(std::get<Refusal>(p));
        return passes = std::move(std::get<Passes>(p)), true;
    }
    /// The bodies at one distance as the game's sort happened to leave them in this frame. False: its order differs from ours in more than that
    bool TiesOfTheGame(u64& moved) {
        std::map<u64, std::size_t> at;
        for (std::size_t i = 0; i < r.selection.size(); ++i) at[r.selection[i]] = i;
        const auto place = [&](const Seen& x) { const auto it = at.find(scene.bodies.at(x.body)); return it != at.end() ? it->second : ~std::size_t{}; };
        const auto before = seen.bodies;
        std::stable_sort(seen.bodies.begin(), seen.bodies.end(), [&](const Seen& a, const Seen& b) { return place(a) < place(b); });
        moved = 0;
        bool ties = true;
        for (std::size_t i = 0; i < before.size(); ++i) moved += !(before[i].body == seen.bodies[i].body), ties = ties && before[i].distance2 == seen.bodies[i].distance2;
        return ties;
    }
    /// Where the game bound another version of a material's constants than the one published for the frame: that one, if it is the material's next. `unknown`: it is neither
    Pass VersionsOfTheGame(const Pass& own, const Pass& game, const Library& library, u64& late, u64& unknown) const {
        Pass p = own;
        for (std::size_t i = 0; i < std::min(own.packets.size(), game.packets.size()); ++i) {
            const Packet &x = own.packets[i], &y = game.packets[i];
            std::vector<u32> slots;
            for (const char* stage : {"vs", "ps"}) if (library.programs[x.program].contains(stage)) for (const json& b : library.programs[x.program][stage]["buffers"]) slots.push_back(b[0] == 0 && b[1] == 3 ? b[2].get<u32>() : ~0u);
            const BodyRec& body = *scene.frame.Get<BodyRec>(x.instance);
            const u64 surface = scene.surfaces.at(scene.frame.Get<ModelRec>(body.placed.mesh)->sections[x.section].surface);
            for (u32 k = 0; k < std::min(x.buffer_count, y.buffer_count); ++k) {
                const Bound &a = own.buffers[x.buffers_at + k], &b = game.buffers[y.buffers_at + k];
                if (a.from != Bound::From::Block || b.from != Bound::From::Block || (slots[k] != 2 && slots[k] != 3)) continue;
                const auto m = own.Bytes(a.block), g = game.Bytes(b.block);
                if (std::ranges::equal(m, g)) continue;
                const auto it = r.later.find(surface);
                const bool next = it != r.later.end() && std::ranges::equal(slots[k] == 2 ? it->second.values.constants : it->second.values.second, g);
                ++(next ? late : unknown);
                if (next) p.buffers[x.buffers_at + k].block = p.Add(g);
            }
        }
        return p;
    }
};
/// A pass in names that outlive an import: two imports of one frame must give the same text, whatever keys their records have
std::vector<std::string> Spelled(const Pass& p, const Scene& s, const std::map<Key, BufferFact>& stepped = {}) {
    const auto range = [&](const Key& k) {
        if (!k.valid()) return std::string{"-"};
        const auto it = stepped.find(k);
        const BufferFact& b = it != stepped.end() ? it->second : s.buffers.at(k);
        return Hex(b.address) + "+" + Hex(b.bytes);
    };
    std::vector<std::string> all;
    for (const Packet& x : p.packets) {
        std::string t = Hex(s.bodies.at(x.instance)) + "/" + std::to_string(x.section) + " p" + std::to_string(x.program) + " r" + std::to_string(int(x.raster.cull)) + "," + std::to_string(x.raster.stencil_reference) + "," + std::to_string(x.raster.stencil_write) +
                        " i" + range(x.indices) + " " + std::to_string(x.first_index) + "+" + std::to_string(x.index_count) + " a" + range(x.args) + "@" + std::to_string(x.args_offset);
        for (u32 i = 0; i < x.buffer_count; ++i) {
            const Bound& b = p.buffers[x.buffers_at + i];
            t += b.from == Bound::From::Nothing ? " -" : b.from == Bound::From::Resource ? " " + range(b.resource) : " =" + std::string{reinterpret_cast<const char*>(p.Bytes(b.block).data()), p.Bytes(b.block).size()};
        }
        for (u32 i = 0; i < x.image_count; ++i) t += " v" + Hex(s.textures.at(p.images[x.images_at + i]));
        for (u32 i = 0; i < x.sampler_count; ++i) t += " s" + std::to_string(p.samplers[x.samplers_at + i]);
        all.push_back(std::move(t));
    }
    return all;
}
/// The persistent scene over the captured frames: after every edit its plan must be, draw for draw and byte for byte, the plan of a scene made from nothing
struct Persistent {
    Mirror mirror;
    std::map<std::string, std::vector<double>> ms;
    static double Ms(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }
    static std::optional<Passes> PlanOf(const Scene& s, const Camera& c, std::span<const ProgramRec> records, std::string& why) {
        auto seen = Select(s.frame, c, 0);
        if (!ok(seen)) return why = std::get<Refusal>(seen).detail, std::nullopt;
        auto p = Plan(s.frame, c, std::get<Selection>(seen), records, s.targets);
        if (!ok(p)) return why = std::string{CodeName(std::get<Refusal>(p).code)} + " " + std::get<Refusal>(p).detail, std::nullopt;
        return std::move(std::get<Passes>(p));
    }
    /// `rings`: the clusters as the pass finds them, for facts read before it
    void Step(const std::string& what, const std::string& at, const Facts& lean, const Facts& whole, const std::vector<Core::GeometryLive::RingNow>& rings, std::span<const ProgramRec> records, const Catalogue& numbers, u32 width, u32 height) {
        std::string why;
        const auto t = std::chrono::steady_clock::now();
        const auto bad = mirror.Sync(lean, numbers, width, height);
        ms[what].push_back(Ms(t));
        if (!g_totals.Check("persistent: " + what + ": edited", !bad, at + (bad ? ": " + bad->detail : ""))) return;
        std::map<Key, BufferFact> stepped;
        for (const auto& r : rings) if (const auto* k = mirror.RingOf(r.cluster); k != nullptr) stepped[k->records] = r.records, stepped[k->previous] = r.previous;
        Scene fresh;
        if (!g_totals.Check("persistent: " + what + ": from nothing beside it", !Import(whole, numbers, width, height, fresh), at)) return;
        const auto ours = PlanOf(mirror.Get(), lean.camera, records, why), its = PlanOf(fresh, whole.camera, records, why);
        if (!g_totals.Check("persistent: " + what + ": both planned", ours && its, at + ": " + why)) return;
        const bool same = Spelled(ours->depth, mirror.Get(), stepped) == Spelled(its->depth, fresh) && Spelled(ours->colour, mirror.Get(), stepped) == Spelled(its->colour, fresh);
        g_totals.Check("persistent: " + what + ": the plan of a scene made from nothing, every draw, binding and constant", same, at);
        const auto& e = mirror.Last();
        std::printf("%s persistent (%s): %zu + %zu draws; edited %u bodies, %u models, %u surfaces, %u clusters, %u resources, removed %u; %.3f ms\n", at.c_str(), what.c_str(), ours->depth.packets.size(), ours->colour.packets.size(), e.bodies, e.models, e.surfaces, e.clusters,
                    e.resources, e.removed, ms[what].back());
    }
    void Over(const std::map<u64, Reading>& readings, std::span<const ProgramRec> records, const Catalogue& numbers, u32 width, u32 height) {
        u64 frame = 0;
        std::vector<const Reading*> all;
        for (const auto& [n, r] : readings) {
            const std::string at = "frame " + std::to_string(n);
            if (!g_totals.Check("persistent: one look behind the batches reads the frame", !r.unread && r.same_clusters, at)) continue;
            Step("frame after frame", at, r.lean, r.facts, r.rings, records, numbers, width, height);
            all.push_back(&r), frame = std::max(frame, r.facts.frame);
        }
        // the captured frames in a wild order, while bodies leave the world and others come back at the list's end: what the cave does not do by itself
        std::vector<u64> gone;
        std::set<u64> out_now;
        for (std::size_t i = 0; i < all.size() * 2; ++i) {
            const Reading& r = *all[i * 5 % all.size()];
            Facts lean = r.lean, whole = r.facts;
            lean.frame = whole.frame = ++frame;
            for (std::size_t k = i * 13 % 37; k < whole.bodies.size(); k += 37) if (const u64 id = whole.bodies[k].object.id; out_now.insert(id).second) gone.push_back(id);
            std::vector<u64> back;
            while (gone.size() > 60) back.push_back(gone.front()), out_now.erase(gone.front()), returned_.push_back(gone.front()), gone.erase(gone.begin());
            for (Facts* f : {&lean, &whole}) {
                std::vector<BodyFact> kept;
                std::map<u64, const BodyFact*> late;
                const std::set<u64> moved{returned_.begin(), returned_.end()};
                for (const BodyFact& b : f->bodies) if (moved.contains(b.object.id)) late[b.object.id] = &b; else if (!out_now.contains(b.object.id)) kept.push_back(b);
                for (std::size_t k = 0; k < returned_.size(); ++k) // (its last return counts)
                    if (!out_now.contains(returned_[k]) && std::find(returned_.begin() + static_cast<std::ptrdiff_t>(k) + 1, returned_.end(), returned_[k]) == returned_.end()) kept.push_back(*late.at(returned_[k]));
                f->bodies = std::move(kept);
            }
            Step("bodies come and go", "step " + std::to_string(i), lean, whole, r.rings, records, numbers, width, height);
        }
        for (const auto& [k, v] : ms) {
            auto s = v;
            std::sort(s.begin(), s.end());
            std::printf("cost: persistent import, %s: median %.3f ms, first %.3f ms, worst %.3f ms\n", k.c_str(), s[s.size() / 2], v.front(), s.back());
        }
    }

private:
    std::vector<u64> returned_;
};
/// What the frame costs one core of this machine, best of five, and what a better order would save (nothing is judged by it)
struct Cost {
    std::map<std::string, std::vector<double>> ms;
    u64 frames{}, packets{}, changes{}, programs{}, bytes{}, blocks{};
    void Take(const Ours& o, std::span<const ProgramRec> records, const Catalogue& numbers, u32 width, u32 height) {
        std::map<std::string, double> best;
        for (int i = 0; i < 5; ++i) {
            auto last = std::chrono::steady_clock::now();
            const auto lap = [&](const char* what) {
                const auto now = std::chrono::steady_clock::now();
                const double t = std::chrono::duration<double, std::milli>(now - last).count();
                const auto [it, fresh] = best.try_emplace(what, t);
                if (!fresh) it->second = std::min(it->second, t);
                last = std::chrono::steady_clock::now();
            };
            geometry::live::Scene scene;
            if (Import(o.r.facts, numbers, width, height, scene)) return;
            lap("import (whole scene, from nothing)");
            const auto seen = Select(scene.frame, o.r.facts.camera, 0);
            lap("select");
            auto plan = Plan(scene.frame, o.r.facts.camera, std::get<Selection>(seen), records, scene.targets);
            lap("plan");
            for (Pass* p : {&std::get<Passes>(plan).depth, &std::get<Passes>(plan).colour}) {
                auto c = Compile(std::move(*p), scene.table, 1, {});
                if (!ok(c)) return;
                const Schedule& s = std::get<Schedule>(c);
                for (u32 k = 0; k < s->spans.size(); ++k) (void)RecordSpan(s, k);
            }
            lap("compile and record");
        }
        for (const auto& [k, v] : best) ms[k].push_back(v);
        ++frames;
        std::set<u32> used;
        u32 before = ~0u;
        for (const Packet& p : o.passes->colour.packets) changes += p.program != before, before = p.program, used.insert(p.program);
        packets += o.passes->colour.packets.size(), programs += used.size(), bytes += o.passes->depth.constants.size() + o.passes->colour.constants.size(), blocks += o.passes->depth.blocks.size() + o.passes->colour.blocks.size();
    }
    void Print() const {
        for (const auto& [k, v] : ms) std::printf("cost: %-36s %.3f ms a frame\n", k.c_str(), std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size()));
        if (frames != 0) std::printf("cost: colour pass %llu draws, %llu program changes, %llu programs; %llu constant blocks, %llu KiB, a frame\n", static_cast<unsigned long long>(packets / frames), static_cast<unsigned long long>(changes / frames),
                                     static_cast<unsigned long long>(programs / frames), static_cast<unsigned long long>(blocks / frames), static_cast<unsigned long long>(bytes / frames >> 10));
    }
};
/// What a frame's comparison is made of, for both passes: [0] depth, [1] colour
/// TLG_TEST_TRIANGLES=1: how many of a pass's triangles can reach the picture at all, one by one and by runs of neighbours in the index buffer (a box each).
/// Measuring only. `depth`: the finished picture's, so what is called hidden is the most an occlusion test could leave out
struct TriangleCount {
    struct Sum { u64 draws, triangles, outside, turned, tiny, kept, moved, unknown, packed, unread; std::array<u64, 4> run_outside, run_hidden, run_turned, run_draws, runs; };
    std::array<Sum, 2> sum{};
    static constexpr std::array<u32, 4> Runs{32, 64, 128, 256};
    void Take(u32 which, const Pass& pass, const Ours& o, const dataset::Set& set, const dataset::Frame& f, u32 width, u32 height, const std::vector<u8>& depth) {
        Sum& t = sum[which];
        const auto bytes = [&](const Key& k) -> std::optional<std::vector<u8>> {
            const auto r = o.scene.buffers.find(k);
            if (r == o.scene.buffers.end()) return std::nullopt;
            const auto c = f.buffers.find({r->second.address, r->second.bytes});
            if (c == f.buffers.end() || !c->second.piece.valid()) return std::nullopt;
            const auto v = set.Bytes(c->second.piece);
            return std::vector<u8>(v.begin(), v.end());
        };
        std::map<Key, std::optional<std::vector<u8>>> held;
        const auto& clip = o.r.facts.camera.clip;
        for (const Packet& p : pass.packets) {
            if (p.args.valid()) { ++t.unknown; continue; }
            const auto& body = *o.scene.frame.Get<BodyRec>(p.instance);
            const auto& model = *o.scene.frame.Get<ModelRec>(body.placed.mesh);
            if (!held.contains(model.vertices)) held[model.vertices] = bytes(model.vertices);
            if (!held.contains(p.indices)) held[p.indices] = bytes(p.indices);
            const auto &v = held[model.vertices], &x = held[p.indices];
            if (!v || !x) { ++t.unknown; continue; }
            const std::optional<std::vector<u8>> *ids = nullptr, *rows = nullptr;
            if (model.streams[0].valid()) {
                for (const Key& k : {model.streams[0], model.streams[1]}) if (!held.contains(k)) held[k] = bytes(k);
                rows = &held[model.streams[0]], ids = &held[model.streams[1]];
                if (!*rows || !*ids) { ++t.unknown; continue; }
                t.packed += p.index_count / 3;
            }
            /// Where the vertex of the pass's index number `k` stands in the body's space
            const auto fetch = [&](u32 k, float* q) {
                const std::size_t at = 2 * (std::size_t{p.first_index} + k);
                u16 index = 0;
                if (at + 2 > x->size()) return false;
                std::memcpy(&index, x->data() + at, 2);
                u32 id = index + body.placement, row = 0;
                if (ids != nullptr) {
                    if (std::size_t{id} * 4 + 4 > (*ids)->size()) return false;
                    std::memcpy(&id, (*ids)->data() + std::size_t{id} * 4, 4), row = id >> 22, id &= 0x3fffff;
                }
                if (std::size_t{id} * 32 + 12 > v->size()) return false;
                std::memcpy(q, v->data() + std::size_t{id} * 32, 12);
                if (rows != nullptr) {
                    float r[16];
                    if (std::size_t{row} * 64 + 64 > (*rows)->size()) return false;
                    std::memcpy(r, (*rows)->data() + std::size_t{row} * 64, 64);
                    const float a = q[0], b = q[1], c = q[2];
                    for (u32 j = 0; j < 3; ++j) q[j] = a * r[j] + b * r[4 + j] + c * r[8 + j] + r[12 + j];
                }
                return true;
            };
            std::array<float, 16> m{};
            for (u32 i = 0; i < 4; ++i) for (u32 j = 0; j < 4; ++j) for (u32 k = 0; k < 4; ++k) m[i * 4 + j] += body.world[i * 4 + k] * clip[k * 4 + j];
            const auto place = [&](const float* q) { std::array<float, 4> r; for (u32 j = 0; j < 4; ++j) r[j] = q[0] * m[j] + q[1] * m[4 + j] + q[2] * m[8 + j] + m[12 + j]; return r; };
            const auto planes = [](const std::array<float, 4>& c) { return u32{c[0] < -c[3]} | u32{c[0] > c[3]} << 1 | u32{c[1] < -c[3]} << 2 | u32{c[1] > c[3]} << 3 | u32{c[2] < 0} << 4 | u32{c[2] > c[3]} << 5; };
            const u32 n = p.index_count / 3;
            ++t.draws, t.triangles += n, t.moved += body.placed.state_high == 1 ? n : 0;
            std::vector<u8> fate(n);
            for (u32 i = 0; i < n; ++i) {
                std::array<std::array<float, 4>, 3> c;
                bool good = true;
                for (u32 k = 0; k < 3; ++k) {
                    float q[3]{};
                    if (!fetch(3 * i + k, q)) { good = false; break; }
                    c[k] = place(q);
                }
                if (!good) { fate[i] = 9, ++t.unread; continue; }
                if ((planes(c[0]) & planes(c[1]) & planes(c[2])) != 0) { fate[i] = 1, ++t.outside; continue; }
                if (c[0][3] > 0 && c[1][3] > 0 && c[2][3] > 0) {
                    float sx[3], sy[3];
                    for (u32 k = 0; k < 3; ++k) sx[k] = (c[k][0] / c[k][3] * .5f + .5f) * width, sy[k] = (.5f - c[k][1] / c[k][3] * .5f) * height;
                    const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
                    if (area == 0 || (p.raster.cull == Cull::Back && area < 0)) { fate[i] = 2, ++t.turned; continue; }
                    const auto none = [](float lo, float hi) { return std::ceil(lo - .5f - 1.f / 256) > std::floor(hi - .5f + 1.f / 256); };
                    if (none(std::min({sx[0], sx[1], sx[2]}), std::max({sx[0], sx[1], sx[2]})) || none(std::min({sy[0], sy[1], sy[2]}), std::max({sy[0], sy[1], sy[2]}))) { fate[i] = 3, ++t.tiny; continue; }
                }
                ++t.kept;
            }
            for (u32 s = 0; s < Runs.size(); ++s) {
                bool before = false;
                for (u32 i = 0; i < n; i += Runs[s]) {
                    const u32 end = std::min(n, i + Runs[s]);
                    float lo[3]{1e30f, 1e30f, 1e30f}, hi[3]{-1e30f, -1e30f, -1e30f};
                    bool good = true, turned = true;
                    for (u32 k = i * 3; k < end * 3; ++k) {
                        float q[3];
                        if (!fetch(k, q)) { good = false; break; }
                        for (u32 a = 0; a < 3; ++a) lo[a] = std::min(lo[a], q[a]), hi[a] = std::max(hi[a], q[a]);
                    }
                    for (u32 k = i; k < end; ++k) turned = turned && (fate[k] == 1 || fate[k] == 2);
                    u32 out = 63; float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, z0 = 1e9f; bool front = true;
                    for (u32 k = 0; k < 8 && good; ++k) {
                        const float q[3]{(k & 1 ? hi : lo)[0], (k & 2 ? hi : lo)[1], (k & 4 ? hi : lo)[2]};
                        const auto c = place(q);
                        out &= planes(c), front = front && c[3] > 0.01f;
                        const float sx = (c[0] / c[3] * .5f + .5f) * width, sy = (.5f - c[1] / c[3] * .5f) * height;
                        x0 = std::min(x0, sx), x1 = std::max(x1, sx), y0 = std::min(y0, sy), y1 = std::max(y1, sy), z0 = std::min(z0, c[2] / c[3]);
                    }
                    bool gone = false;
                    ++t.runs[s];
                    if (good && out != 0) t.run_outside[s] += end - i, gone = true;
                    else if (good && front) {
                        bool hidden = true;
                        for (int y = std::max(0, int(std::floor(y0)) - 1); hidden && y <= std::min(int(height) - 1, int(std::floor(y1)) + 1); ++y)
                            for (int xx = std::max(0, int(std::floor(x0)) - 1); hidden && xx <= std::min(int(width) - 1, int(std::floor(x1)) + 1); ++xx) {
                                float d = 1; std::memcpy(&d, depth.data() + 4 * (std::size_t(y) * width + xx), 4);
                                hidden = z0 > d;
                            }
                        if (hidden) t.run_hidden[s] += end - i, gone = true;
                        else if (turned) t.run_turned[s] += end - i;
                    }
                    if (!gone) t.run_draws[s] += !before;
                    before = !gone;
                }
            }
        }
    }
    void Print(u64 frames) const {
        for (u32 w = 0; w < 2; ++w) {
            const Sum& t = sum[w];
            const double n = std::max<double>(1, t.triangles), f = std::max<double>(1, frames);
            std::printf("TRIANGLES %s, a frame: %.0f draws (%.0f by the GPU or unread), %.0f triangles (%.0f of moving bodies, %.0f packed, %.0f not readable): outside the view %.1f %%, turned away %.1f %%, no texel's centre %.1f %%, left %.1f %%\n", w == 0 ? "depth" : "colour",
                        t.draws / f, t.unknown / f, t.triangles / f, t.moved / f, t.packed / f, t.unread / f, 100 * t.outside / n, 100 * t.turned / n, 100 * t.tiny / n, 100 * t.kept / n);
            for (u32 s = 0; s < Runs.size(); ++s)
                std::printf("   runs of %3u: %.0f a frame; outside %.1f %%, hidden (most) %.1f %%, wholly turned away besides %.1f %%; %.0f draws then\n", Runs[s], t.runs[s] / f, 100 * t.run_outside[s] / n, 100 * t.run_hidden[s] / n, 100 * t.run_turned[s] / n, t.run_draws[s] / f);
        }
    }
} g_triangles;
struct Game { Shot cleared, before, after; std::array<json, 2> text; std::array<std::optional<Pass>, 2> pass; std::array<std::unique_ptr<Names>, 2> names; };
struct Raw { u64 frames{}, equal{}, texels{}; } g_raw;
u64 g_runs_seen = 0, g_runs_frames = 0;
u64 Texels(const Shot& a, const Shot& b) {
    u64 n = 0;
    std::vector<bool> other(a.stencil.size());
    for (u32 t = 0; t < ColourCount; ++t) for (std::size_t i = 0; i < other.size(); ++i) if (std::memcmp(&a.colour[t][4 * i], &b.colour[t][4 * i], 4) != 0) other[i] = true;
    for (std::size_t i = 0; i < other.size(); ++i) n += other[i] || std::memcmp(&a.depth[4 * i], &b.depth[4 * i], 4) != 0 || a.stencil[i] != b.stencil[i];
    return n;
}
/// Both passes from the cleared targets on, the second over what the first left: nothing of the game's drawing is under ours
std::optional<Shot> Whole(const dataset::Set& set, const dataset::Frame& f, const Library& library, Device& device, const Names& mine, const std::array<Pass, 2>& p, const Game& g, std::string& why) {
    auto depth = Run(set, f, library, device, mine, p[0], g.text[0]["samplers"], g.cleared, why);
    if (!depth) return std::nullopt;
    Shot under = g.before; // (its colour targets: cleared by the game behind its depth passes)
    under.depth = depth->depth, under.stencil = depth->stencil;
    return Run(set, f, library, device, mine, p[1], g.text[1]["samplers"], under, why);
}
std::optional<Shot> Whole(const dataset::Set& set, const dataset::Frame& f, const Library& library, Device& device, const Ours& o, const std::array<Pass, 2>& p, const Game& g, std::string& why) {
    return Whole(set, f, library, device, Names{o.scene, o.r.samplers}, p, g, why);
}
/// What the running game does on a compared frame, over the capture: the same reader, persistent scene, plan and verdict (geometry_live/own.cpp). Every texel in
/// which the game's picture differs from ours as it is must be found in one of the pictures drawn with what the game left to chance
struct LiveWay {
    Mirror mirror;
    std::ofstream uses; ///< (--uses FILE: what every frame's two passes declare, for chain.cpp)
    std::ofstream told; ///< (--verdicts FILE: the word on every frame's picture, for gbuffer_live.cpp)
    u64 raw{}, unexplained{};
    static u64 Print(const Shot& s) {
        u64 h = verdicts::Start;
        for (const auto& c : s.colour) h = verdicts::Print(c, h);
        return verdicts::Print(s.stencil, verdicts::Print(s.depth, h));
    }
    std::array<u64, 3> causes{};
    static Picture Of(const Shot& s) {
        Picture p;
        for (u32 i = 0; i < ColourCount; ++i) p.colour[i] = s.colour[i].data();
        return p.depth = s.depth.data(), p.stencil = s.stencil.data(), p;
    }
    /// What the game need not prepare any more (own.cpp Take), against the lists it filed this frame's batches in
    std::map<u64, u64> shapes;
    void Bypass(const Reading& r, const std::string& at) {
        if (!g_totals.Check("bypass: the game's lists are in the capture", r.unfiled.empty() && !r.main_order.empty(), at + r.unfiled)) return;
        std::map<u64, u32> place;
        for (u32 i = 0; i < r.selection.size(); ++i) place[r.selection[i]] = i;
        std::vector<u32> rest, left;
        std::map<u64, Standing> standing;
        for (const BodyFact& b : r.lean.bodies) if (b.object.detailed) standing[b.object.id] = StandingOf(b, r.lean);
        g_totals.Check("bypass: ours sees the bodies the game listed", standing.size() == r.selection.size() && std::ranges::all_of(r.selection, [&](u64 id) { return standing.contains(id); }), at);
        std::string wrong;
        u32 elsewhere = 0;
        for (u32 i = 0; i < r.selection.size(); ++i) {
            const u64 id = r.selection[i];
            const auto it = r.filed.find(id);
            const bool main_only = it != r.filed.end() && it->second == std::set<u32>{0x478};
            (standing[id].ours ? left : rest).push_back(i);
            if (standing[id].ours && !main_only) wrong += " " + Hex(id);
            elsewhere += it != r.filed.end() && !main_only;
        }
        g_totals.Check("bypass: what is left out was filed in the main list and in no other", wrong.empty(), at + wrong);
        render::KeepLast(rest, left);
        const std::set<u32> kept(rest.begin(), rest.end());
        std::vector<u32> order, shortened;
        for (const u64 id : r.main_order) order.push_back(place.contains(id) ? place[id] : ~0u);
        for (const u32 i : order) if (kept.contains(i)) shortened.push_back(i);
        g_totals.Check("bypass: the main list is in the first list's order", std::ranges::is_sorted(order) && !order.empty() && order.back() != ~0u, at);
        g_totals.Check("bypass: the shortened list is not empty and ends with the same batch", !shortened.empty() && shortened.back() == order.back(), at);
        u32 changed = 0, fresh = 0;
        for (const auto& [id, x] : standing) {
            const auto it = shapes.find(id);
            fresh += it == shapes.end(), changed += it != shapes.end() && it->second != x.shape, shapes[id] = x.shape;
        }
        std::printf("%s bypass: %zu bodies listed, %zu need no preparation, %zu still prepared (%u of them in other lists); %u new, %u in another shape than last time\n", at.c_str(), r.selection.size(), left.size(), rest.size(), elsewhere, fresh, changed);
    }
    void Frame(const dataset::Set& set, const dataset::Frame& f, const Library& library, const Shelf& shelf, Device& device, const Reading& r, const Game& g, const std::string& at) {
        Planned plan;
        {   // (was the camera moving while this was captured?)
            const geometry::Camera& c = r.lean.camera;
            float most = 0;
            for (u32 i = 0; i < 16; ++i) most = std::max(most, std::fabs(c.clip[i] - c.previous_clip[i]));
            std::printf("camera %s: clip against the previous one, largest difference %.7f; eye moved %.7f\n", at.c_str(), static_cast<double>(most), static_cast<double>(std::fabs(c.eye[0] - c.previous_eye[0]) + std::fabs(c.eye[1] - c.previous_eye[1]) + std::fabs(c.eye[2] - c.previous_eye[2])));
        }
        std::string why = MakePlan(r.lean, mirror, shelf, device.width, device.height, &r.selection, 0, plan);
        if (!g_totals.Check("live way: planned", why.empty(), at + ": " + why)) return;
        g_totals.Check("live way: the game's order is ours but among bodies at one distance", plan.only_ties, at);
        Bypass(r, at);
        Names mine{mirror.Get(), r.samplers};
        for (const auto& x : r.rings) if (const auto k = plan.rings.find(x.cluster); k != plan.rings.end())
            for (const auto& [key, b] : {std::pair{k->second.records, x.records}, std::pair{k->second.previous, x.previous}}) if (key.valid()) mine.ranges[key] = {b.address, b.bytes};
        if (uses.is_open()) for (const u32 n : {0u, 1u}) {
            accesses::Pass p{f.Number(), n == 0 ? "g-buffer depth" : "g-buffer colour", {}};
            const auto targets = Device::Views(f.line["snapshots"]["after"]);
            const auto& scene = mirror.Get();
            for (const Use& u : plan.ours[n].schedule->uses) {
                if (u.stage == Stage::DepthTarget) p.all.insert({true, (*targets[ColourCount])["view"], 1, u.stage, u.write});
                else if (u.stage == Stage::ColorTarget) p.all.insert({true, (*targets[std::find(scene.targets.colour.begin(), scene.targets.colour.end(), u.resource) - scene.targets.colour.begin()])["view"], 1, u.stage, u.write});
                else if (u.stage == Stage::Pixel && scene.textures.contains(u.resource)) p.all.insert({true, mine.views.at(u.resource), 1, u.stage, u.write});
                else p.all.insert({false, mine.ranges.at(u.resource).first + u.offset, u.bytes, u.stage, u.write});
            }
            accesses::Write(uses, p);
        }
        const auto draw = [&](u32 which, bool newer) -> std::optional<Shot> {
            const Pair& pair = which == 0 ? plan.ours : *plan.ties;
            std::array<Pass, 2> p{pair[0].schedule->pass, pair[1].schedule->pass};
            if (newer) {
                const auto all = NewerMaterials(plan, which, r.later);
                if (all.empty()) return std::nullopt;
                for (const Newer& n : all) std::copy(n.bytes.begin(), n.bytes.end(), p[n.pass].constants.begin() + p[n.pass].blocks[n.block].at);
            }
            return Whole(set, f, library, device, mine, p, g, why);
        };
        const auto ours = draw(0, false);
        if (!g_totals.Check("live way: drawn", ours.has_value(), at + ": " + why)) return;
        std::array<std::optional<Shot>, 3> other{plan.ties ? draw(1, false) : std::nullopt, draw(0, true), plan.ties ? draw(1, true) : std::nullopt};
        std::vector<Picture> pictures;
        std::vector<u32> which;
        for (u32 i = 0; i < 3; ++i) if (other[i]) pictures.push_back(Of(*other[i])), which.push_back(i);
        const Comparison c = Judge(Of(g.after), Of(*ours), pictures, device.width, device.height);
        if (told.is_open()) told << verdicts::Line(f.Number(), {c.unexplained != 0 ? verdicts::Kind::Unexplained : c.raw == 0 ? verdicts::Kind::Equal : verdicts::Kind::Mix, Print(*ours), Print(g.after), c.raw}) << std::endl;
        raw += c.raw, unexplained += c.unexplained;
        for (std::size_t i = 0; i < which.size(); ++i) causes[which[i]] += c.explained[i];
        g_totals.Check("live way: every texel that differs has its cause", c.unexplained == 0, at + ": " + std::to_string(c.unexplained) + " of " + std::to_string(c.raw));
        u64 edge = 0; // a picture wrong on purpose has no cause
        Shot wrong = g.after;
        wrong.colour[1][4 * 777] ^= 1, wrong.stencil[778] ^= 0x40;
        const Comparison w = Judge(Of(wrong), Of(*ours), pictures, device.width, device.height);
        edge = w.unexplained - c.unexplained;
        g_totals.Check("live way: two texels changed by one bit are seen and not explained", edge == 2, at + ": " + std::to_string(edge));
    }
};
/// Wrong on purpose: each must be seen. And the fields our own arithmetic rounds otherwise than the engine's: must not be
void Controls(const dataset::Set& set, const dataset::Frame& f, const Library& library, std::span<const ProgramRec> records, Device& device, Ours& o, const Game& g, const std::string& at) {
    std::string why;
    const auto shot = [&](const Passes& p) { return Whole(set, f, library, device, o, {p.depth, p.colour}, g, why); };
    const Passes right = *o.passes;
    const auto base = shot(right);
    if (!g_totals.Check("control: the plan itself", base.has_value(), why)) return;
    const auto seen = [&](const char* what, const Passes& p) {
        const auto x = shot(p);
        const u64 n = x ? Texels(*x, *base) : 0;
        g_totals.Check("control: wrong on purpose is seen", n != 0, at + ": " + what + " " + why);
        std::printf("%s control: %s: %llu texels\n", at.c_str(), what, static_cast<unsigned long long>(n));
    };
    Camera c = o.r.facts.camera;
    c.previous_clip[12] += 0.01f;
    if (o.Make(records, c)) seen("last frame's camera a centimetre aside", *o.passes);
    c = o.r.facts.camera, c.eye[0] += 0.001f;
    if (o.Make(records, c)) seen("the eye a millimetre aside", *o.passes);
    Passes p = right;
    p.colour.packets.erase(p.colour.packets.begin());
    seen("the nearest draw left out", p);
    p = right, p.colour.packets.front().raster.stencil_reference ^= 0x40;
    seen("the nearest draw with the other stencil value", p);
    p = right;
    for (const Packet& x : p.colour.packets) if (x.image_count > 1 && !(p.colour.images[x.images_at] == p.colour.images[x.images_at + 1])) { std::swap(p.colour.images[x.images_at], p.colour.images[x.images_at + 1]); break; }
    seen("two textures of one draw exchanged", p);
    p = right, p.depth.packets.clear();
    seen("no depth pass", p);
    p = right;
    for (Pass* x : {&p.depth, &p.colour}) for (const auto& b : x->blocks) if (b.bytes == sizeof(ViewBlock)) {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        for (const auto& [from, to] : {std::pair{offsetof(ViewBlock, view_from_clip), offsetof(ViewBlock, eye)}, std::pair{offsetof(ViewBlock, previous_from_clip), sizeof(ViewBlock)}})
            for (std::size_t i = from; i < to; i += 4) std::memcpy(x->constants.data() + b.at + i, &nan, 4);
    }
    const auto x = shot(p);
    g_totals.Check("control: no program of these passes reads the view block's inverses", x && Texels(*x, *base) == 0, at + " " + why);
    o.passes = right;
}

int main(int argc, char** argv) {
    LiveWay live_way;
    std::setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
    if (argc < 2) return std::puts("gbuffer DATASET [--cpu] [--frames A-B] [--import] [--oracle-only] [--texels FILE] [--probe X,Y]"), 2;
    headless::Pick pick = headless::Pick::Gpu;
    u64 first = 0, last = ~0ull;
    bool only_import = false; // (the persistent scene's checks alone: seconds)
    bool oracle_only = false, probe = false;
    std::ofstream texels;
    u32 probe_x = 0, probe_y = 0; ///< one texel of the game's draws and of the game's targets, every plane, in hex
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--import") only_import = true;
        else if (a == "--bench" && i + 1 < argc) g_bench = static_cast<u32>(std::atoi(argv[++i]));
        else if (a == "--cpu") pick = headless::Pick::Cpu;
        else if (a == "--uses" && i + 1 < argc) live_way.uses.open(argv[++i], std::ios::trunc);
        else if (a == "--verdicts" && i + 1 < argc) live_way.told.open(argv[++i], std::ios::trunc);
        else if (a == "--frames" && i + 1 < argc) { if (std::sscanf(argv[++i], "%lu-%lu", &first, &last) < 1) return 2; }
        else if (a == "--texels" && i + 1 < argc) texels.open(argv[++i], std::ios::trunc); // (every texel the game's draws leave other than the game's: frame, pass, x, y, planes as bits)
        else if (a == "--oracle-only") oracle_only = true; // (the game's own draws alone: for order experiments on a private copy)
        else if (a == "--probe" && i + 1 < argc) { if (std::sscanf(argv[++i], "%u,%u", &probe_x, &probe_y) != 2) return 2; probe = true; }
        else return std::printf("unknown: %s\n", a.c_str()), 2;
    }
    dataset::Set set;
    if (const std::string why = set.Open(argv[1]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    std::erase_if(set.passes, [](const dataset::Frame& f) { return f.line.value("pass", "") != "gbuffer"; }); // (the second light's passes stand there too)
    if (set.passes.empty()) return std::puts("FAIL the set has no G-buffer pass"), 1;
    Device device;
    if (!device.Open(pick)) return std::puts("FAIL device objects"), 1;
    const Library library{set};
    const std::vector<ProgramRec> records = library.Records();
    const Catalogue catalogue = library.Numbers();
    replay::Mapped memory;
    Core::NativeGuest::g_image_base = set.about["image_base"];
    std::vector<replay::Range> ranges;
    for (const json& r : set.about["base"]["ranges"]) ranges.push_back({r[0], r[1]});
    if (const std::string why = memory.Reserve(ranges); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    std::map<u64, Reading> readings;
    Read(set, memory, readings);
    {
        const auto v = Device::Views(set.passes.front().line["snapshots"]["before"]);
        if (std::getenv("TLG_TEST_RUNS") == nullptr && std::getenv("TLG_TEST_TRIANGLES") == nullptr) Persistent{}.Over(readings, records, catalogue, (*v[0])["size"][0], (*v[0])["size"][1]);
    }
    // A structural test only. No reference shaders, textures or pixels are
    // inferred from a missing capture. Compare independently published bodies
    // and section geometry with the real list, including duplicate sections.
    if (std::getenv("TLG_TEST_FORWARD_DEPTH")) {
        u32 complete=0, draws=0;
        Mirror sorted_mirror;
        ForwardProof evidence;
        for (auto& [n,r] : readings) {
            Catalogue stub{[](ProgramName, bool, bool){return 0u;},1};
            const std::array<ProgramRec,1> empty{};
            if (!r.unfiled.empty() || !r.whole || r.unread || sorted_mirror.Sync(r.lean,stub,320,180)) continue;
            const auto& scene=sorted_mirror.Get();
            Planned sorted_plan;
            sorted_plan.generation=sorted_mirror.Generation();
            auto selection=Select(scene.frame,r.lean.camera,0);
            if (!ok(selection)) continue;
            auto plan=ForwardDepth(scene.frame,r.lean.camera,std::get<Selection>(selection),empty,scene.targets);
            if (!ok(plan)) {
                std::printf("sorted refusal: %s\n",std::get<Refusal>(plan).detail.c_str());
                continue;
            }
            decltype(r.sorted) actual;
            for (const auto& packet:std::get<Pass>(plan).packets) {
                const auto& b=*scene.frame.Get<BodyRec>(packet.instance);
                const auto& m=*scene.frame.Get<ModelRec>(b.placed.mesh);
                sorted_plan.sections.push_back({scene.bodies.at(packet.instance),
                    scene.surfaces.at(m.sections.at(packet.section).surface),packet.first_index,
                    packet.index_count,packet.program,packet.raster.cull});
                actual.emplace_back(scene.bodies.at(packet.instance),packet.first_index,packet.index_count,
                                    scene.surfaces.at(m.sections.at(packet.section).surface));
            }
            evidence.Observe(sorted_plan);
            ++evidence.equal;
            if (complete<5) ++evidence.controls; // simulated visibility for the readiness test only
            if (sorted_plan.sections.size()>1) {
                auto& s=sorted_plan.sections;
                const auto before=s;
                ++s.front().count;
                g_totals.Check("range resets evidence",!evidence.Same(sorted_plan));
                s=before;
                s.front()=s.back();
                g_totals.Check("duplicate resets evidence",!evidence.Same(sorted_plan));
                s=before;
                ++s.front().program;
                g_totals.Check("new shader resets evidence",!evidence.Same(sorted_plan));
                s=before;
                sorted_plan.generation=std::make_shared<const u8>(0);
                g_totals.Check("new import resets evidence",!evidence.Same(sorted_plan));
            }
            const bool exact=actual==r.sorted;
            g_totals.Check("sorted depth order",exact,"frame "+std::to_string(n));
            auto broken=actual;
            if (!broken.empty()) ++std::get<1>(broken.front());
            g_totals.Check("changed range must fail",broken!=r.sorted);
            std::ranges::sort(actual); std::ranges::sort(r.sorted);
            const bool equal=actual==r.sorted && !actual.empty();
            g_totals.Check("sorted depth membership",equal,"frame "+std::to_string(n));
            std::printf("sorted frame %llu planned %zu original %zu order %s membership %d\n",
                static_cast<unsigned long long>(n),actual.size(),r.sorted.size(),exact?"same":"different",equal);
            ++complete; draws+=actual.size();
        }
        g_totals.Check("sorted depth frames",complete==set.passes.size() && draws!=0);
        g_totals.Check("sorted depth cohort",evidence.Ready());
    }
    if (only_import) std::fflush(stdout), std::_Exit(g_totals.Failed() == 0 ? 0 : 1);
    u64 draws = 0, late_total = 0;
    const Shelf shelf = library.AsShelf();
    bool controls = true;
    Cost cost;
    for (const dataset::Frame& f : set.passes) {
        if (f.Number() < first || f.Number() > last) continue;
        const std::string at = "frame " + std::to_string(f.Number());
        std::string why;
        // the game's own draws first
        const json& shots = f.line["snapshots"];
        device.MakeTargets(shots["before"]);
        Game g{Device::Take(set, shots["cleared"]), Device::Take(set, shots["before"]), Device::Take(set, shots["after"]), {json::parse(set.Text(f, "depth_draws")), json::parse(set.Text(f, "colour_draws"))}, {}, {}};
        for (const u32 c : {0u, 1u}) {
            g.names[c] = std::make_unique<Names>(FrameStamp{1, f.Number() + 1, 1});
            g.pass[c] = Tapped(set, library, g.text[c], *g.names[c], c == 1, why);
            if (!g_totals.Check("oracle: every draw of the game is one our encoder knows", g.pass[c].has_value(), at + ": " + why)) break;
            draws += g.pass[c]->packets.size();
            const auto shot = Run(set, f, library, device, *g.names[c], *g.pass[c], g.text[c]["samplers"], c == 1 ? g.before : g.cleared, why);
            if (g_totals.Check("oracle: drawn from the capture alone", shot.has_value(), at + ": " + why)) Same(c == 1 ? "oracle: the game's draws give the game's targets" : "oracle: the game's depth draws give the game's depth", at, *shot, c == 1 ? g.after : g.before, device.width, c == 1);
            if (texels.is_open() && shot) {
                const Shot& game = c == 1 ? g.after : g.before;
                for (std::size_t t = 0; t < shot->stencil.size() && shot->depth.size() == game.depth.size() && shot->stencil.size() == game.stencil.size(); ++t) {
                    u32 planes = 0;
                    if (c == 1) for (u32 i = 0; i < ColourCount; ++i) planes |= u32{std::memcmp(shot->colour[i].data() + t * 4, game.colour[i].data() + t * 4, 4) != 0} << i;
                    planes |= u32{std::memcmp(shot->depth.data() + t * 4, game.depth.data() + t * 4, 4) != 0} << ColourCount | u32{shot->stencil[t] != game.stencil[t]} << (ColourCount + 1);
                    if (planes != 0) texels << f.Number() << ' ' << (c == 1 ? "colour" : "depth") << ' ' << t % device.width << ' ' << t / device.width << ' ' << planes << '\n';
                }
                texels.flush();
            }
            if (probe && shot && probe_x < device.width && probe_y < device.height) {
                const Shot& game = c == 1 ? g.after : g.before;
                const std::size_t t = std::size_t{probe_y} * device.width + probe_x;
                const auto word = [&](const std::vector<u8>& v) { u32 w = 0; std::memcpy(&w, v.data() + t * 4, 4); return w; };
                std::printf("PROBE %s %s pass at %u,%u:", at.c_str(), c == 1 ? "colour" : "depth", probe_x, probe_y);
                if (c == 1) for (u32 i = 0; i < ColourCount; ++i) std::printf(" %s %08x/%08x", TargetNames[i], word(shot->colour[i]), word(game.colour[i]));
                std::printf(" depth %08x/%08x stencil %02x/%02x (the draws/the game)\n", word(shot->depth), word(game.depth), shot->stencil[t], game.stencil[t]);
            }
        }
        if (!g.pass[0] || !g.pass[1] || oracle_only) continue;
        // ours
        Ours o{readings[f.Number()], {}, {}, {}, {}};
        if (!g_totals.Check("ours: the readers find all they read in the capture", o.r.whole && o.r.missing.empty(), at + ": " + o.r.missing)) continue;
        if (!g_totals.Check("ours: a scene and a selection", o.Scene(catalogue, device.width, device.height), at + ": " + o.refused)) continue;
        std::vector<u64> a, b = o.r.selection;
        for (const Seen& x : o.seen.bodies) a.push_back(o.scene.bodies.at(x.body));
        std::sort(a.begin(), a.end()), std::sort(b.begin(), b.end());
        g_totals.Check("ours: the bodies the engine selected", a == b, at + ": " + std::to_string(a.size()) + " and " + std::to_string(b.size()));
        if (!g_totals.Check("ours: a plan", o.Make(records, o.r.facts.camera), at + ": " + o.refused)) continue;
        if (std::getenv("TLG_TEST_TRIANGLES") != nullptr) {
            g_triangles.Take(0, o.passes->depth, o, set, f, device.width, device.height, g.after.depth), g_triangles.Take(1, o.passes->colour, o, set, f, device.width, device.height, g.after.depth);
            continue;
        }
        const Names mine{o.scene, o.r.samplers};
        for (const u32 c : {0u, 1u}) Compare(c == 1 ? "colour pass" : "depth pass", at, c == 1 ? o.passes->colour : o.passes->depth, mine, *g.pass[c], *g.names[c], library);
        cost.Take(o, records, catalogue, device.width, device.height);
        // raw: our plan as it is
        const auto raw = Whole(set, f, library, device, o, {o.passes->depth, o.passes->colour}, g, why);
        if (!g_totals.Check("ours: drawn", raw.has_value(), at + ": " + why)) continue;
        const u64 other = Texels(*raw, g.after);
        ++g_raw.frames, g_raw.equal += other == 0, g_raw.texels += other;
        if (std::getenv("TLG_TEST_RUNS") != nullptr) {
            render::runs::Cache cache{{.settle = 0, .budget = ~0ull >> 1}};
            std::map<std::pair<u64, u64>, std::vector<u8>> unpacked;
            const auto read = [&](u64 address, void* to, std::size_t bytes) { // (what the device had of the pass's buffers)
                for (const auto& [at, c] : f.buffers) if (address >= at.first && address + bytes <= at.first + at.second && c.piece.valid()) {
                    auto& v = unpacked[at];
                    if (v.empty()) { const auto fresh = set.Bytes(c.piece); v.assign(fresh.begin(), fresh.end()); }
                    if (address - at.first + bytes > v.size()) continue;
                    return std::memcpy(to, v.data() + (address - at.first), bytes), true;
                }
                return false;
            };
            Pair pair;
            for (const u32 c : {0u, 1u}) {
                auto made = std::make_shared<ScheduleData>();
                made->pass = c == 1 ? o.passes->colour : o.passes->depth, pair[c].schedule = made;
            }
            VisiblePair visible;
            for (u32 i = 0; i < 3; ++i) cache.Step(read), CullRuns(o.scene, o.r.facts.camera, pair, cache, visible);
            const auto t = std::chrono::steady_clock::now();
            CullRuns(o.scene, o.r.facts.camera, pair, cache, visible);
            const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count();
            const auto cut = [&]() -> std::optional<Shot> {
                g_visible = &visible[0];
                auto depth = Run(set, f, library, device, mine, o.passes->depth, g.text[0]["samplers"], g.cleared, why);
                if (!depth) return g_visible = nullptr, std::nullopt;
                Shot under = g.before;
                under.depth = depth->depth, under.stencil = depth->stencil, g_visible = &visible[1];
                auto shot = Run(set, f, library, device, mine, o.passes->colour, g.text[1]["samplers"], under, why);
                return g_visible = nullptr, shot;
            };
            const auto shot = cut();
            const auto n = cache.Count();
            std::printf("RUNS %s: depth %llu of %llu triangles, colour %llu of %llu kept (%llu without boxes), %zu ranges for %zu draws, %llu meshes, %llu ready, %llu refused, choice %.0f us, texels that differ %lld\n", at.c_str(),
                        (unsigned long long)visible[0].kept, (unsigned long long)visible[0].triangles, (unsigned long long)visible[1].kept, (unsigned long long)visible[1].triangles, (unsigned long long)visible[1].unknown, visible[1].ranges.size(),
                        visible[1].Draws(), (unsigned long long)n.meshes, (unsigned long long)n.ready, (unsigned long long)n.refused, us, shot ? (long long)Texels(*raw, *shot) : -1ll);
            if (f.Number() == first || g_runs_frames == 0) for (const std::string& w : cache.Why()) std::printf("   refused %s\n", w.c_str());
            g_totals.Check("runs: cut to what the camera sees, every bit of the picture is the same", shot && Texels(*raw, *shot) == 0, at + ": " + why);
            // the control: one more run left out of the largest cut draw must be seen in some frame
            u32 most = 0;
            for (u32 i = 0; i < visible[1].Draws(); ++i) if (visible[1].whole[i] == 0 && visible[1].at[i + 1] - visible[1].at[i] > visible[1].at[most + 1] - visible[1].at[most]) most = i;
            for (u32 i = visible[1].at[most]; i < visible[1].at[most + 1]; ++i) visible[1].ranges[i].count = 0;
            const auto broken = cut();
            g_runs_seen += broken && Texels(*raw, *broken) != 0, ++g_runs_frames;
            continue;
        }
        if (const auto again = Whole(set, f, library, device, o, {o.passes->depth, o.passes->colour}, g, why)) g_totals.Check("ours: the same picture twice", Texels(*raw, *again) == 0, at);
        live_way.Frame(set, f, library, shelf, device, o.r, g, at);
        if (controls) Controls(set, f, library, records, device, o, g, at), controls = false;
        // explained: what the game left to chance in this frame, taken from it. Everything else stays ours, and no texel may differ
        u64 ties = 0, late = 0, unknown = 0, misplaced = 0;
        g_totals.Check("explained: the game's order is ours but among bodies at one distance", o.TiesOfTheGame(ties), at);
        if (!g_totals.Check("explained: a plan", o.Make(records, o.r.facts.camera), at + ": " + o.refused)) continue;
        for (const u32 c : {0u, 1u}) {
            const auto &x = (c == 1 ? o.passes->colour : o.passes->depth).packets, &y = g.pass[c]->packets;
            for (std::size_t i = 0; i < std::max(x.size(), y.size()); ++i) misplaced += i >= x.size() || i >= y.size() || !(LineOf(x[i], mine, library) == LineOf(y[i], *g.names[c], library));
        }
        g_totals.Check("explained: then every draw is at the game's place", misplaced == 0, at + ": " + std::to_string(misplaced));
        const std::array<Pass, 2> p{o.VersionsOfTheGame(o.passes->depth, *g.pass[0], library, late, unknown), o.VersionsOfTheGame(o.passes->colour, *g.pass[1], library, late, unknown)};
        g_totals.Check("explained: material constants other than ours are the material's next version", unknown == 0, at + ": " + std::to_string(unknown));
        late_total += late;
        std::printf("%s: %zu of %zu bodies, %zu + %zu draws; ours as it is: %llu texels differ; the game moved %llu bodies among equals and drew with %llu later constant blocks\n", at.c_str(), o.seen.bodies.size(), o.r.facts.bodies.size(),
                    o.passes->depth.packets.size(), o.passes->colour.packets.size(), static_cast<unsigned long long>(other), static_cast<unsigned long long>(ties), static_cast<unsigned long long>(late));
        const auto shot = Whole(set, f, library, device, o, p, g, why);
        if (g_totals.Check("explained: drawn", shot.has_value(), at + ": " + why)) Same("explained: both our passes from the cleared targets on give the game's targets, every bit", at, *shot, g.after, device.width, true);
    }
    if (g_runs_frames != 0) g_totals.Check("runs: a draw left out on purpose is seen", g_runs_seen != 0, std::to_string(g_runs_seen) + " of " + std::to_string(g_runs_frames));
    std::printf("RAW ours as it is: %llu of %llu frames equal in every bit, %llu texels differ in the others together; %llu constant blocks of a later version in the game's draws\n", static_cast<unsigned long long>(g_raw.equal), static_cast<unsigned long long>(g_raw.frames),
                static_cast<unsigned long long>(g_raw.texels), static_cast<unsigned long long>(late_total));
    std::printf("LIVE WAY %llu texels differ as it is; cause: bodies at one distance %llu, later material version %llu, both %llu, none %llu\n", static_cast<unsigned long long>(live_way.raw), static_cast<unsigned long long>(live_way.causes[0]),
                static_cast<unsigned long long>(live_way.causes[1]), static_cast<unsigned long long>(live_way.causes[2]), static_cast<unsigned long long>(live_way.unexplained));
    cost.Print();
    if (std::getenv("TLG_TEST_TRIANGLES") != nullptr) g_triangles.Print(set.passes.size());
    for (const auto& [slot, w] : g_words) {
        std::printf("constants b%u: %llu blocks, %llu differ\n", slot, static_cast<unsigned long long>(w.blocks), static_cast<unsigned long long>(w.differing));
        u32 shown = 0;
        for (const auto& [o, e] : w.words) if (++shown <= 80) std::printf("   +0x%x: %llu times, at most %u steps\n", o, static_cast<unsigned long long>(e.first), e.second);
    }
    g_totals.Check("no validation message", device.d.validation == 0, std::to_string(device.d.validation));
    for (const auto& [k, v] : g_totals.n) std::printf("%s %-70s %llu held, %llu failed\n", v[1] == 0 ? "ok  " : "BAD ", k.c_str(), static_cast<unsigned long long>(v[0]), static_cast<unsigned long long>(v[1]));
    std::printf("%s G-buffer replay: %zu frames, %llu of the game's draws\n", g_totals.Failed() == 0 ? "PASS" : "FAIL", set.passes.size(), static_cast<unsigned long long>(draws));
    std::fflush(stdout);
    std::_Exit(g_totals.Failed() == 0 ? 0 : 1); // (the process ends here: nothing is torn down)
}
