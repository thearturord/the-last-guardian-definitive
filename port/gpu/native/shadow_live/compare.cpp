// SPDX-License-Identifier: GPL-2.0-or-later
// compare: see live.h. One comparison at a time: facts from the cull and the batches, the plan on the spot worker, our draws as one job of the frame stream
// behind the game's, the images back to the host, compared on a thread of our own.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "shadow_live/gpu.h"
#include "shadow_live/depth_diff.h"
#include "shadow_live/live.h"
#include "shadow_live/reader.h"
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/native_shadow_census.h"
#include "native/native_vkb.h"
#include "native/vkb_core/vkb_device.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_fixed_state.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"

namespace Core::ShadowLive {
using namespace shadow;
using namespace shadow::live;
using json = nlohmann::json;
namespace VStream = Core::Vkb::Stream;
namespace {
constexpr u32 Size = Gpu::Size;

u64 EnvU64(const char* name, u64 fallback) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != 0 ? std::strtoull(v, nullptr, 0) : fallback;
}
template <class F>
bool Guarded(F&& fn) {
    return NativeDraw::GuardedCall([](void* p) { (*static_cast<std::remove_reference_t<F>*>(p))(); }, &fn);
}

// ----- one comparison
struct Drawing { // one of our images
    Schedule schedule;
    std::shared_ptr<Unit> unit;
    std::vector<Command> commands;
};
struct Shot {
    u64 number{};
    ViewFacts facts;
    Scene scene;
    std::vector<u64> engine_selection;
    std::vector<std::array<float, 16>> worlds_at_cull;
    std::map<u64, MaterialFact> materials_early; ///< as read when the batches were made
    std::map<u64, ModelFact> models_early;
    std::set<u64> material_faults;
    std::vector<Drawing> drawings;
    bool control{};
    std::map<Key, BufferBinding> buffers;
    std::map<Key, ImageBinding> images;
    vk::Sampler sampler{};
    Core::Vkb::ViewImage slot{};
    json report;
    // the recording thread -> the comparing thread
    std::atomic<u64> value{0};
    std::atomic<bool> recorded{false};
    std::string refused; ///< written before `recorded`
};
struct CollectSink final : CommandSink {
    std::vector<Command>& to;
    explicit CollectSink(std::vector<Command>& t) : to(t) {}
    bool Submit(const std::vector<Command>& unit) override {
        to = unit;
        return true;
    }
};
struct State {
    std::mutex m;
    std::string folder;
    u64 after{}, every{}, cap{}, dumps{};
    std::atomic<u64> light_views{0}, cull_calls{0}, number{0};
    std::atomic<bool> busy{false}; ///< a sampled view is on its way, from the cull to its report
    std::shared_ptr<Shot> culled;  ///< (m) taken at the cull, waiting for its batches
    u64 culled_view{};
    std::shared_ptr<Shot> batched; ///< (m) waiting for its spot pass
    u64 batched_view{};
    std::chrono::steady_clock::time_point since{};
    std::unordered_map<u64, u32> own_program;  ///< (m) INHERITED: material -> the hash of its own vertex program, from the game's draws
    std::unordered_map<u64, u32> shader_hash;  ///< (m)
    Gpu gpu; ///< the spot worker that holds `busy`
    std::condition_variable wake;
    std::deque<std::shared_ptr<Shot>> done; ///< (m) for the comparing thread
    bool thread{};
    std::size_t dumped_sections{}; ///< the comparing thread
};
State& S() {
    static State* s = [] {
        auto* n = new State;
        if (const char* d = std::getenv("TLG_SHADOW_LIVE"); d != nullptr) n->folder = d;
        std::error_code ignored;
        std::filesystem::create_directories(n->folder, ignored);
        n->after = EnvU64("TLG_SHADOW_LIVE_AFTER", 150), n->every = std::max<u64>(EnvU64("TLG_SHADOW_LIVE_EVERY", 30), 1);
        n->cap = EnvU64("TLG_SHADOW_LIVE_CAP", 12), n->dumps = EnvU64("TLG_SHADOW_LIVE_DUMP", 2);
        return n;
    }();
    return *s;
}
void Write(const json& j) {
    static std::mutex m;
    const std::scoped_lock lock{m};
    if (std::FILE* f = std::fopen((S().folder + "/comparisons.jsonl").c_str(), "a"); f != nullptr) {
        const std::string s = j.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
        std::fwrite(s.data(), 1, s.size(), f);
        std::fclose(f);
    }
}
/// The sampled view ends here without a comparison
void GiveUp(Shot& shot, const std::string& why) {
    shot.report["n"] = shot.number, shot.report["result"] = "not compared", shot.report["why"] = why;
    Write(shot.report);
    S().busy.store(false, std::memory_order_release);
}
json ToJson(const DepthDiff& d) {
    return {{"texels", d.texels}, {"differing", d.differing}, {"closer", d.closer}, {"farther", d.farther}, {"only_ours", d.only_ours}, {"only_theirs", d.only_theirs},
            {"drawn_ours", d.drawn_ours}, {"drawn_theirs", d.drawn_theirs}, {"max_abs", d.max_abs}, {"max_steps", d.max_steps}, {"box", json::array({d.x0, d.y0, d.x1, d.y1})}};
}
void CompareMain() {
    State& s = S();
    for (;;) {
        std::shared_ptr<Shot> shot;
        {
            std::unique_lock lock{s.m};
            s.wake.wait(lock, [&] { return !s.done.empty(); });
            shot = std::move(s.done.front());
            s.done.pop_front();
        }
        bool finished = false;
        for (u32 i = 0; i < 1000 && !finished; ++i) { // (20 s)
            finished = shot->recorded.load(std::memory_order_acquire) && (!shot->refused.empty() || VStream::CompletedValue() >= shot->value.load(std::memory_order_acquire));
            if (!finished) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!finished) { // our image and buffer may still be in use: no further comparison in this run
            shot->report["n"] = shot->number, shot->report["result"] = "not compared", shot->report["why"] = "the job was not finished after 20 s; stopped";
            Write(shot->report);
            continue;
        }
        for (Drawing& d : shot->drawings) d.unit->Completed();
        if (!shot->refused.empty()) {
            GiveUp(*shot, shot->refused);
            continue;
        }
        std::vector<std::vector<float>> image(1 + shot->drawings.size());
        for (std::size_t i = 0; i < image.size(); ++i) {
            const auto from = s.gpu.Read(static_cast<u32>(i));
            image[i].assign(from.begin(), from.end());
        }
        json& r = shot->report;
        const DepthDiff same = CompareDepth(image[1], image[0], Size, 1.f);
        r["n"] = shot->number, r["result"] = same.differing == 0 ? "equal" : "different", r["drawn_sections"] = ToJson(same);
        if (image.size() > 2) r[shot->control ? "control" : "whole_plan"] = ToJson(CompareDepth(image[2], image[0], Size, 1.f));
        json where = json::array(); // (the first differing texels: alone or in a patch)
        for (std::size_t i = 0; i < image[0].size() && where.size() < 24 && same.differing != 0; ++i) {
            if (std::memcmp(&image[0][i], &image[1][i], 4) != 0) where.push_back({i % Size, i / Size, image[0][i], image[1][i]});
        }
        r["texels_x_y_game_ours"] = where;
        const std::size_t sections = shot->drawings[0].schedule->pass.packets.size(); // (one dump per kind of view)
        if (same.differing != 0 && s.dumps != 0 && sections != s.dumped_sections) {
            --s.dumps, s.dumped_sections = sections;
            for (std::size_t i = 0; i < image.size(); ++i) {
                const std::string name = fmt::format("{}/shot_{:03}_{}.f32", s.folder, shot->number, i == 0 ? "game" : i == 1 ? "ours" : shot->control ? "control" : "whole");
                if (std::FILE* f = std::fopen(name.c_str(), "wb"); f != nullptr) {
                    std::fwrite(image[i].data(), 1, Gpu::ImageBytes, f);
                    std::fclose(f);
                }
            }
        }
        Write(r);
        s.busy.store(false, std::memory_order_release);
    }
}

Bindings BindingsOf(const Shot& shot, const Gpu& g) {
    return {.buffer = [&shot](const Key& k) { const auto it = shot.buffers.find(k); return it != shot.buffers.end() ? std::optional{it->second} : std::nullopt; },
            .image = [&shot](const Key& k) { const auto it = shot.images.find(k); return it != shot.images.end() ? std::optional{it->second} : std::nullopt; },
            .sampler = [&shot](u32) { return shot.sampler; },
            .pipeline = [&g](const PipelineKey& k) { return g.Find(k); },
            .layout = g.Layout(),
            .storage_alignment = Core::Vkb::Device::Instance().StorageMinAlignment()};
}
struct CompareJob final : VStream::Job {
    std::shared_ptr<Shot> shot;
    bool prepared{};
    /// Stream order: the buffers as the game's own draws before us found them
    void Prepare() override {
        prepared = true;
        for (const Drawing& d : shot->drawings) {
            for (const Use& u : d.schedule->uses) {
                if (u.stage == Stage::DepthTarget || u.stage == Stage::Pixel || shot->buffers.contains(u.resource)) continue;
                const BufferFact& f = shot->scene.buffers.at(u.resource);
                Core::Vkb::BufferWindow w;
                if (Core::Vkb::FindBuffer(f.address, f.bytes, w)) shot->buffers[u.resource] = {w.buffer, w.offset, f.bytes};
            }
        }
    }
    void Run(vk::CommandBuffer cmd) override {
        if (!prepared) Prepare();
        const Gpu& g = S().gpu;
        const Bindings b = BindingsOf(*shot, g);
        std::string why;
        for (const Drawing& d : shot->drawings) {
            if (!Resolves(*d.schedule, b, why)) break;
        }
        if (why.empty()) {
            Draw(cmd, g, b);
        }
        shot->refused = why;
        shot->value.store(VStream::RecordingValue(), std::memory_order_release);
        shot->recorded.store(true, std::memory_order_release);
    }
    void Draw(vk::CommandBuffer cmd, const Gpu& g, const Bindings& b) {
        std::vector<VStream::Use> uses{VStream::ImageUse(shot->slot.image, false)};
        for (const auto& [k, x] : shot->buffers) uses.push_back(VStream::BufferUse(x.buffer, x.offset, x.bytes, false));
        for (const auto& [k, x] : shot->images) uses.push_back(VStream::ImageUse(x.image, x.image == g.Target().image));
        VStream::BreakPass(cmd);
        (void)VStream::Hazard(cmd, uses);
        std::vector<std::span<const Command>> units;
        for (const Drawing& d : shot->drawings) units.emplace_back(d.commands);
        g.Record(cmd, {shot->slot.image, shot->slot.range.baseMipLevel, shot->slot.range.baseArrayLayer}, units, b);
        Core::Vkb::Graphics::ForgetDrawState(); // (the next draw of this recording sends its pipeline, state and set again)
    }
};

u32 HashOf(State& s, u64 shader) { // (s.m held; guarded by the caller)
    if (shader == 0) return 0;
    const auto it = s.shader_hash.find(shader);
    return it != s.shader_hash.end() ? it->second : s.shader_hash[shader] = static_cast<u32>(Core::ShadowCensus::ShaderHash(shader));
}
bool Same(const MaterialFact& a, const MaterialFact& b) {
    return a.surface_code == b.surface_code && a.surface_sub == b.surface_sub && a.flags == b.flags && a.word_d0 == b.word_d0 && a.own_word == b.own_word && a.texture == b.texture &&
           a.columns == b.columns && a.constants.has_value() == b.constants.has_value() && (!a.constants || std::memcmp(a.constants->data(), b.constants->data(), sizeof *a.constants) == 0);
}
bool Same(const ModelFact& a, const ModelFact& b) {
    return a.render_data == b.render_data && a.vertices == b.vertices && a.indices == b.indices && a.streams == b.streams;
}
/// The game's device state for a draw against ours; the first difference's name, else null
const char* StateDiffers(const VkbVulkan::FixedState* f, bool two_sided) {
    if (f == nullptr) return "no state";
    const auto& v = f->viewports[0];
    const auto& c = f->scissors[0];
    if (!f->depth_test || !f->depth_write || f->depth_clear || f->depth_compare != vk::CompareOp::eLessOrEqual) return "depth test";
    if (f->depth_bias && (f->depth_bias_constant != 0.f || f->depth_bias_slope != 0.f)) return "depth bias";
    if (f->cull_mode != (two_sided ? vk::CullModeFlags{} : vk::CullModeFlags{vk::CullModeFlagBits::eBack})) return "culling";
    if (f->front_face != vk::FrontFace::eClockwise) return "front face";
    if (f->polygon_mode != vk::PolygonMode::eFill || f->primitive_restart || f->rasterizer_discard || f->depth_bounds_test || f->stencil_test) return "raster state";
    if (!f->depth_clamp || !f->depth_clip || f->negative_one_to_one || f->clip_disabled) return "depth range";
    if (v.x != 0.f || v.y != float(Size) || v.width != float(Size) || v.height != -float(Size) || v.minDepth != 0.f || v.maxDepth != 1.f) return "viewport";
    if (c.offset.x > 0 || c.offset.y > 0 || c.extent.width < Size || c.extent.height < Size) return "scissor";
    return nullptr;
}
Result<Drawing> MakeDrawing(const Scene& scene, Pass pass) {
    auto schedule = Compile(std::move(pass), scene.table, {});
    if (!ok(schedule)) return std::get<Refusal>(schedule);
    Drawing d;
    d.schedule = std::get<Schedule>(schedule), d.unit = std::make_shared<Unit>(d.schedule);
    for (u32 i = 0; i < d.schedule->spans.size(); ++i) {
        auto chunk = RecordSpan(d.schedule, i);
        if (!ok(chunk)) return std::get<Refusal>(chunk);
        if (auto bad = d.unit->Deliver(std::get<Chunk>(std::move(chunk)))) return *bad;
    }
    CollectSink sink{d.commands};
    if (auto bad = d.unit->Commit(sink, Live{1, scene.atlas})) return *bad;
    return d;
}
std::string Text(const Refusal& r) {
    return std::string(CodeName(r.code)) + ": " + r.detail;
}

/// The whole comparison on the spot worker: plan, check against the game's draws, our units, the job. An answer: why not.
std::string Compare(const std::shared_ptr<Shot>& shot, u32 view_type, u64 pass_block, u64 dsv_view, const std::vector<EngineDraw>& draws) {
    State& s = S();
    ViewFacts& v = shot->facts;
    json& r = shot->report;
    v.pass = view_type, v.slot = 0;
    // our selection first: only what it picks is read further
    std::vector<std::size_t> casters;
    {
        Scene first;
        if (const auto bad = Import(v, first)) return "facts refused: " + Text(*bad);
        const auto sel = Select(first.snap, RequestOf(v, first));
        if (!ok(sel)) return "selection refused: " + Text(std::get<Refusal>(sel));
        for (const Key& k : std::get<Selection>(sel).casters) casters.push_back(first.objects.at(k));
    }
    std::set<u64> ours, theirs(shot->engine_selection.begin(), shot->engine_selection.end());
    for (const std::size_t i : casters) ours.insert(v.objects[i].id);
    u32 only_ours = 0, only_theirs = 0;
    for (const u64 o : ours) only_ours += !theirs.contains(o);
    for (const u64 o : theirs) only_theirs += !ours.contains(o);
    r["casters"] = {{"ours", ours.size()}, {"game", theirs.size()}, {"only_ours", only_ours}, {"only_game", only_theirs}};

    // the selected objects' models, materials and groups as they are now, beside the game's own reads; `moved`: they were different when the batches were made
    u32 moved_materials = 0, moved_models = 0, faults = 0, torn = 0;
    std::map<u64, MaterialFact> materials;
    std::map<u64, ModelFact> models;
    for (const std::size_t i : casters) {
        const ObjectFact& o = v.objects[i];
        if (!models.contains(o.model)) {
            ModelFact m;
            if (!Guarded([&] { m = ReadModel(o.model); })) ++faults;
            if (const auto it = shot->models_early.find(o.model); it != shot->models_early.end()) moved_models += !Same(it->second, m);
            models[o.model] = m;
        }
        for (const SectionFact& sec : o.sections) {
            if (sec.material == 0 || materials.contains(sec.material)) continue;
            MaterialFact m;
            bool whole = false;
            if (!Guarded([&] { for (u32 t = 0; t < 4 && !whole; ++t) m = {}, whole = ReadMaterial(sec.material, m); })) ++faults, m = {};
            if (!whole) ++torn, m.constants.reset();
            if (const auto it = shot->materials_early.find(sec.material); it != shot->materials_early.end()) moved_materials += !Same(it->second, m);
            materials[sec.material] = m;
        }
        if (o.group != 0 && !v.groups.contains(o.group)) {
            GroupFact g;
            if (!Guarded([&] { g = ReadGroup(o.group, view_type); })) ++faults;
            v.groups[o.group] = g;
        }
    }
    v.models = std::move(models), v.materials = std::move(materials);
    if (!Guarded([&] { v.second_reference = NativeGuest::R<float>(pass_block + 0x1a0); })) ++faults;
    r["read"] = {{"materials", v.materials.size()}, {"models", v.models.size()}, {"groups", v.groups.size()}, {"faults", faults}, {"materials_torn", torn},
                 {"materials_moved_since_batches", moved_materials}, {"models_moved_since_batches", moved_models}, {"second_reference", v.second_reference}};

    // inherited from the game's draws: its own programs' names and the pass's sampler
    std::set<u64> samplers;
    std::map<u64, std::pair<u32, u32>> hashes; // record -> programs
    u64 sampler_object = 0;
    {
        const std::scoped_lock lock{s.m};
        for (const EngineDraw& d : draws) {
            (void)Guarded([&] { hashes[d.record] = {HashOf(s, d.vs), HashOf(s, d.ps)}; });
            if (d.sampler != 0) samplers.insert(d.sampler), sampler_object = sampler_object != 0 ? sampler_object : d.sampler;
        }
        for (auto& [id, m] : v.materials) {
            if (const auto it = s.own_program.find(id); m.Own() && it != s.own_program.end()) m.own_vertex_program = it->second;
        }
    }
    r["samplers"] = samplers.size();
    if (samplers.size() > 1) return "the game's cutout draws use more than one sampler";
    v.sampler = sampler_object != 0 ? 1 : 0;
    if (sampler_object != 0) {
        const auto look = Core::Vkb::Aa::LookFor(0);
        if (!Guarded([&] { shot->sampler = Core::Vkb::SamplerFor(sampler_object, false, look.bias_q, look.aniso); }) || !shot->sampler) return "the sampler could not be made";
    }

    Scene& scene = shot->scene;
    if (const auto bad = Import(v, scene)) return "facts refused: " + Text(*bad);
    const auto sel = Select(scene.snap, RequestOf(v, scene));
    if (!ok(sel)) return "selection refused: " + Text(std::get<Refusal>(sel));
    auto audit = AuditView(scene.snap, std::get<Selection>(sel), scene.target);
    if (!ok(audit)) return "plan refused: " + Text(std::get<Refusal>(audit));
    const Audit& plan = std::get<Audit>(audit);
    std::map<std::string, u32> blockers;
    for (const Refusal& b : plan.blockers) ++blockers[Text(b)];
    std::map<std::string, u32> strides; // (the element sizes a refusal may come from)
    for (const auto& [id, m] : v.models) ++strides[fmt::format("{} bytes % 32 = {}", m.vertices.stride, m.vertices.bytes % VertexBytes)];
    r["vertex_elements"] = strides;
    r["planned"] = plan.planned.size(), r["skipped"] = plan.skipped, r["blocked"] = blockers;

    // the game's draws found in the plan, and what each side would do with them
    std::map<std::pair<u64, u64>, const Packet*> by_section; // object, primitive
    for (const Packet& p : plan.planned) {
        const ObjectFact& o = v.objects[scene.objects.at(p.instance)];
        by_section[{o.id, o.sections[p.section].id}] = &p;
    }
    json missing = json::array(), odd = json::array(), cells = json::array();
    std::map<std::string, u32> variants;
    std::set<const Packet*> drawn;
    u32 missing_count = 0, matrices = 0, matrices_differ = 0, state_differs = 0, range_differs = 0, texture_differs = 0, texture_slot = 0, unread = 0;
    float matrix_gap = 0;
    std::map<std::string, u32> programs;
    for (const EngineDraw& d : draws) {
        u64 object = 0, primitive = 0;
        std::array<float, 16> matrix{};
        if (!Guarded([&] { object = NativeGuest::R<u64>(d.batch + 0x70), primitive = NativeGuest::R<u64>(d.record + 0x28), matrix = ReadBatchMatrix(d.batch); })) {
            ++unread;
            continue;
        }
        const auto [vs, ps] = hashes[d.record];
        if (vs == program::OwnCells) { // (the column count as the game bound it, which constant slots its program reads, and ours)
            const auto m = v.materials.find(d.material);
            const float mine = m != v.materials.end() ? m->second.columns.value_or(std::numeric_limits<float>::quiet_NaN()) : std::numeric_limits<float>::quiet_NaN();
            cells.push_back({{"constant_slots", fmt::format("{:#x}", d.constant_slots)}, {"game", d.slot12_z1}, {"ours", mine}, {"equal", std::memcmp(&mine, &d.slot12_z1, 4) == 0}});
        }
        const auto it = by_section.find({object, primitive});
        if (it == by_section.end()) {
            ++missing_count;
            if (missing.size() < 12) missing.push_back({{"object", object}, {"primitive", primitive}, {"selected", ours.contains(object)}, {"vs", fmt::format("{:08x}", vs)}, {"ps", fmt::format("{:08x}", ps)}});
            continue;
        }
        const Packet& p = *it->second;
        drawn.insert(&p);
        ++programs[fmt::format("{:08x} {:08x} variant {}", vs, ps, static_cast<u32>(p.variant))];
        bool equal = true;
        for (std::size_t row = 0; row < 4; ++row) {
            for (std::size_t col = 0; col < 4; ++col) {
                const float a = p.clip_from_object[4 * row + col], b = matrix[4 * col + row];
                if (std::memcmp(&a, &b, 4) != 0) equal = false, matrix_gap = std::max(matrix_gap, std::fabs(a - b));
            }
        }
        ++matrices, matrices_differ += !equal;
        const char* state = StateDiffers(static_cast<const VkbVulkan::FixedState*>(d.fixed), p.raster == 1);
        state_differs += state != nullptr;
        const bool range = d.kind == 2 ? (p.source == DrawSource::Single || (p.source == DrawSource::ProducerList && p.args_offset != d.args_offset)) : (p.first_index != d.first || p.index_count != d.count);
        range_differs += range;
        bool texture = false;
        if (p.alpha_texture.valid() && d.texture != 0) {
            u64 view = 0;
            (void)Guarded([&] { view = NativeGuest::R<u64>(d.texture + 0x10); });
            texture = view != scene.textures.at(p.alpha_texture), texture_slot += d.texture_slot != 0;
        }
        texture_differs += texture;
        if ((!equal || state != nullptr || range || texture) && odd.size() < 12) {
            odd.push_back({{"object", object}, {"vs", fmt::format("{:08x}", vs)}, {"ps", fmt::format("{:08x}", ps)}, {"matrix_equal", equal}, {"state", state != nullptr ? state : "same"}, {"range_equal", !range}, {"texture_equal", !texture}, {"texture_slot", d.texture_slot}});
        }
    }
    u32 extra = 0, extra_unexplained = 0;
    for (const Packet& p : plan.planned) {
        if (drawn.contains(&p)) continue;
        ++extra, extra_unexplained += !v.objects[scene.objects.at(p.instance)].may_skip;
    }
    r["draws"] = {{"game", draws.size()}, {"in_plan", drawn.size()}, {"not_in_plan", missing_count}, {"unread", unread}, {"plan_only", extra}, {"plan_only_unexplained", extra_unexplained},
                  {"matrices", matrices}, {"matrices_differ", matrices_differ}, {"matrix_gap", matrix_gap}, {"state_differs", state_differs}, {"range_differs", range_differs},
                  {"texture_differs", texture_differs}, {"texture_not_slot_0", texture_slot}, {"programs", programs}, {"missing", missing}, {"odd", odd}};
    r["cell_columns"] = cells;
    if (missing_count + unread != 0) r["note"] = "the plan lacks sections the game drew: the images cannot be equal";
    if (drawn.empty()) return "nothing of the game's draws is in the plan";

    // ours with the same sections; then the whole plan when it is complete, or every fourth time the control: one section left out must show
    Pass pass;
    pass.stamp = scene.snap.Stamp(), pass.light = scene.light, pass.target = scene.target, pass.viewport = {0.f, 0.f, float(Size), float(Size)};
    Pass same = pass, second = pass;
    for (const Packet& p : plan.planned) if (drawn.contains(&p)) same.packets.push_back(p);
    shot->control = shot->number % 4 == 3 && same.packets.size() > 1;
    if (shot->control) {
        second.packets = same.packets;
        const auto most = std::max_element(second.packets.begin(), second.packets.end(), [](const Packet& a, const Packet& b) { return a.index_count < b.index_count; });
        r["control_left_out"] = {{"variant", static_cast<u32>(most->variant)}, {"indices", most->index_count}};
        second.packets.erase(most);
    } else {
        second.packets = plan.planned;
    }
    const bool two = shot->control || plan.blockers.empty();
    for (Pass* p : {&same, &second}) {
        if (p == &second && !two) break;
        auto d = MakeDrawing(scene, std::move(*p));
        if (!ok(d)) return "unit refused: " + Text(std::get<Refusal>(d));
        shot->drawings.push_back(std::get<Drawing>(std::move(d)));
    }

    // the device side
    if (!Core::Vkb::Device::Ready()) return "no device";
    const VkbVulkan::Instance& device = Core::Vkb::Device::Instance();
    if (const char* why = s.gpu.Make({device.GetDevice(), device.GetAllocator(), device.IsDepthClipEnableSupported()})) return why;
    if (!Core::Vkb::ViewImageFor(dsv_view, shot->slot)) return "the slot's depth view is not known";
    const auto& slot = shot->slot;
    if (slot.width != Size || slot.height != Size || slot.samples != 1 || (slot.format != vk::Format::eD32Sfloat && slot.format != vk::Format::eD32SfloatS8Uint)) return "the slot is not 2048 x 2048 D32";
    shot->images[scene.atlas] = s.gpu.Target();
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    for (const Drawing& d : shot->drawings) {
        for (const Packet& p : d.schedule->pass.packets) {
            s.gpu.MakePipeline(KeyOf(PipelineOf(d.schedule->pass, p)));
            if (!p.alpha_texture.valid() || shot->images.contains(p.alpha_texture)) continue;
            ImageBinding i{.layout = vk::ImageLayout::eGeneral};
            if (!Core::Vkb::ViewForCompute(scene.textures.at(p.alpha_texture), vk::ImageViewType::e2D, vk::CommandBuffer{}, i.view, &i.image)) return "an alpha texture has no 2D view";
            shot->images[p.alpha_texture] = i;
        }
    }
    auto job = std::make_unique<CompareJob>();
    job->work = VStream::Work::Other, job->no_prerecord = true, job->shot = shot;
    VStream::Enqueue(std::move(job));
    {
        const std::scoped_lock lock{s.m};
        if (!s.thread) s.thread = true, std::thread(CompareMain).detach();
        s.done.push_back(shot);
    }
    s.wake.notify_one();
    return {};
}
} // namespace

bool On() {
    static const bool on = [] {
        const char* d = std::getenv("TLG_SHADOW_LIVE");
        return d != nullptr && *d != 0;
    }();
    return on;
}

void NoteCull(u64 scene) {
    using NativeGuest::R;
    State& s = S();
    u64 view = 0;
    bool cached = true;
    if (!Guarded([&] {
            view = R<u64>(scene + 0x1bb38); // (the first light view: atlas slot 0)
            cached = view == 0 || (R<u8>(R<u64>(R<u64>(view + 0x198)) + 0x238) & 8) != 0;
        }) || cached) {
        return;
    }
    const u64 seen = s.light_views.fetch_add(1, std::memory_order_relaxed);
    if (seen < s.after || s.cull_calls.fetch_add(1, std::memory_order_relaxed) % s.every != 0) return;
    if (s.busy.load(std::memory_order_acquire)) { // one that never reached its spot pass is given up (the light was dropped)
        const std::scoped_lock lock{s.m};
        auto& waiting = s.culled ? s.culled : s.batched;
        if (waiting && std::chrono::steady_clock::now() - s.since > std::chrono::seconds(3)) {
            const auto lost = std::move(waiting);
            waiting = nullptr;
            GiveUp(*lost, "its spot pass was not seen");
        }
        return;
    }
    if (s.number.load(std::memory_order_relaxed) >= s.cap) return;
    auto shot = std::make_shared<Shot>();
    shot->number = s.number.fetch_add(1, std::memory_order_relaxed);
    s.busy.store(true, std::memory_order_release);
    shot->facts.frame = seen + 1;
    if (!Guarded([&] { ReadView(scene, view, shot->facts), shot->engine_selection = ReadEngineSelection(view); })) {
        GiveUp(*shot, "a read of the view faulted at the cull");
        return;
    }
    const std::scoped_lock lock{s.m};
    s.culled = std::move(shot), s.culled_view = view, s.since = std::chrono::steady_clock::now();
}

void NoteBatches(u64 view, u64 frame_view) {
    State& s = S();
    std::shared_ptr<Shot> shot;
    {
        const std::scoped_lock lock{s.m};
        if (!s.culled || s.culled_view != view) return;
        shot = std::move(s.culled);
        s.culled = nullptr;
    }
    ViewFacts& v = shot->facts;
    if (!Guarded([&] { ReadCamera(frame_view, v); })) {
        GiveUp(*shot, "a read of the light camera faulted");
        return;
    }
    // what the engine's constants were made of just now (the box and the selection stay the cull's)
    u32 moved = 0, faults = 0;
    for (ObjectFact& o : v.objects) {
        if (!o.component || o.state_low == 0) continue;
        std::array<float, 16> w{};
        if (!Guarded([&] { w = ReadWorld(o.id); })) {
            ++faults;
            continue;
        }
        moved += std::memcmp(w.data(), o.world.data(), sizeof w) != 0;
        o.world = w;
        if (!shot->models_early.contains(o.model)) {
            ModelFact m;
            if (Guarded([&] { m = ReadModel(o.model); })) shot->models_early[o.model] = m;
            else ++faults;
        }
        for (const SectionFact& sec : o.sections) {
            if (sec.material == 0 || shot->materials_early.contains(sec.material)) continue;
            MaterialFact m;
            if (Guarded([&] { (void)ReadMaterial(sec.material, m); })) shot->materials_early[sec.material] = m;
            else ++faults;
        }
    }
    shot->report["batches"] = {{"objects", v.objects.size()}, {"worlds_moved_since_cull", moved}, {"faults", faults}};
    const std::scoped_lock lock{s.m};
    s.batched = std::move(shot), s.batched_view = frame_view, s.since = std::chrono::steady_clock::now();
}

void NoteSpot(u64 frame_view, u32 view_type, u64 pass_block, u64 dsv_view, const std::vector<EngineDraw>& draws, u32 described, u32 not_issued, bool faulted) {
    State& s = S();
    std::shared_ptr<Shot> shot;
    {
        const std::scoped_lock lock{s.m};
        for (const EngineDraw& d : draws) { // learned from every pass: which program a material's own one is
            (void)Guarded([&] {
                using NativeGuest::R;
                const u64 own = R<u64>(d.material + 0x48);
                if ((own != 0 && (R<u32>(own + 0x28) & 1) != 0) || (R<u32>(d.material + 0xd4) & 0x100) != 0) s.own_program[d.material] = HashOf(s, d.vs);
            });
        }
        if (!s.batched || s.batched_view != frame_view) return;
        shot = std::move(s.batched);
        s.batched = nullptr;
    }
    shot->report["game"] = {{"described", described}, {"issued", draws.size()}, {"described_not_issued", not_issued}, {"view_type", view_type}};
    if (faulted) {
        GiveUp(*shot, "the game's own run faulted");
        return;
    }
    if (const std::string why = Compare(shot, view_type, pass_block, dsv_view, draws); !why.empty()) GiveUp(*shot, why);
}
} // namespace Core::ShadowLive
