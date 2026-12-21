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
#include "render_core/image_diff.h"
#include "shadow_live/live.h"
#include "shadow_live/sun.h"
#include "shadow_live/depth_choice.h"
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
const u32 Size = Gpu::Size();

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
    std::vector<std::string> extra; ///< what the drawings behind the second are (reports only: the plan with the values of another moment)
    std::size_t plain{};      ///< of `drawings`: the comparison itself; the rest are probes
    std::vector<json> probes; ///< what each probe drew
    std::map<Key, std::pair<u64, u64>> copied; ///< probes: buffer -> where its bytes are in the last image's place, and how many
    std::set<Key> on_device;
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
    bool Submit(std::vector<Command>&& unit) override {
        to = std::move(unit);
        return true;
    }
};
struct State {
    std::mutex m;
    std::string folder;
    u64 after{}, every{}, cap{}, dumps{}, probes{};
    std::atomic<u64> light_views{0}, cull_calls{0}, number{0};
    std::atomic<bool> busy{false}; ///< a sampled view is on its way, from the cull to its report
    std::map<u64,std::shared_ptr<Shot>> splits;
    std::array<unsigned,4> sunSeen{},sunUsed{};
    PassTimer sunTimer;
    bool timerMade{};
    std::shared_ptr<Shot> culled;  ///< (m) taken at the cull, waiting for its batches
    u64 culled_view{};
    std::shared_ptr<Shot> batched; ///< (m) waiting for its spot pass
    u64 batched_view{};
    std::chrono::steady_clock::time_point since{};
    std::unordered_map<u64, u32> own_program;  ///< (m) INHERITED: material -> the hash of its own vertex program, from the game's draws
    std::unordered_map<u64, u32> shader_hash;  ///< (m)
    u32 gpu_images{5};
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
        if (CompareSun()) n->folder=std::getenv("TLG_M4_SUN_COMPARE");
        std::error_code ignored;
        std::filesystem::create_directories(n->folder, ignored);
        n->after = EnvU64("TLG_SHADOW_LIVE_AFTER", 150), n->every = std::max<u64>(EnvU64("TLG_SHADOW_LIVE_EVERY", 30), 1);
        n->cap = EnvU64("TLG_SHADOW_LIVE_CAP", 12), n->dumps = EnvU64("TLG_SHADOW_LIVE_DUMP", 2), n->probes = EnvU64("TLG_SHADOW_LIVE_PROBE", 0);
        if (n->probes != 0) n->gpu_images = 56; // (16 MB each, only for a diagnosis)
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
        std::vector<std::vector<float>> image(1 + (shot->plain != 0 ? shot->plain : shot->drawings.size()));
        for (std::size_t i = 0; i < image.size(); ++i) {
            const auto from = s.gpu.Read(static_cast<u32>(i));
            image[i].assign(from.begin(), from.end());
        }
        json& r = shot->report;
        const DepthDiff same = CompareDepth(image[1], image[0], Size, 1.f);
        r["n"] = shot->number, r["result"] = same.differing == 0 ? "equal" : "different", r["drawn_sections"] = ToJson(same);
        for (std::size_t i = 0; i < shot->extra.size() && i + 3 < image.size(); ++i) r[shot->extra[i]] = ToJson(CompareDepth(image[i + 3], image[0], Size, 1.f));
        if (image.size() > 2) r[shot->control ? "control" : "whole_plan"] = ToJson(CompareDepth(image[2], image[0], Size, 1.f));
        json where = json::array(); // (the first differing texels: alone or in a patch)
        for (std::size_t i = 0; i < image[0].size() && where.size() < 24 && same.differing != 0; ++i) {
            if (std::memcmp(&image[0][i], &image[1][i], 4) != 0) where.push_back({i % Size, i / Size, image[0][i], image[1][i]});
        }
        r["texels_x_y_game_ours"] = where;
        if (!shot->probes.empty()) { // the groups' data as the device left it: arguments, and how many instances' positions are inside the light's view
            json groups = json::array();
            for (const Packet& p : shot->drawings[0].schedule->pass.packets) {
                if (!p.records.valid()) continue;
                const BufferFact records = shot->scene.buffers.at(p.records);
                json g = {{"variant", static_cast<u32>(p.variant)}, {"instances", p.instances}, {"indices", p.index_count}};
                // (as the device had it when our job began: copied out by it)
                const auto words = [&](const Key& k) {
                    const auto it = shot->copied.find(k);
                    const std::span<const float> all = s.gpu.Read(s.gpu.Images() - 1);
                    return it != shot->copied.end() ? all.subspan(it->second.first / 4, it->second.second / 4) : std::span<const float>{};
                };
                const auto ints = [](std::span<const float> w, std::size_t n) {
                    json a = json::array();
                    for (std::size_t i = 0; i < std::min(n, w.size()); ++i) a.push_back(std::bit_cast<u32>(w[i]));
                    return a;
                };
                const auto rec = words(p.records);
                u32 inside = 0, unscaled = 0;
                for (std::size_t i = 0; i + 32 <= rec.size(); i += 32) {
                    const float* q = &rec[i];
                    std::array<float, 4> c{};
                    for (std::size_t k = 0; k < 4; ++k) c[k] = p.clip_from_object[4 * k] * q[3] + p.clip_from_object[4 * k + 1] * q[7] + p.clip_from_object[4 * k + 2] * q[11] + p.clip_from_object[4 * k + 3];
                    inside += c[3] > 0.f && std::fabs(c[0]) <= c[3] && std::fabs(c[1]) <= c[3] && c[2] >= 0.f && c[2] <= c[3];
                    unscaled += q[p.variant == DepthVariant::GroupBlendCutout ? 31 : 16] == 0.f;
                }
                g["inside"] = inside, g["unscaled"] = unscaled, g["records"] = rec.size() / 32;
                json first = json::array();
                for (std::size_t i = 0; i < std::min<std::size_t>(32, rec.size()); ++i) first.push_back(rec[i]);
                g["first"] = first, g["args"] = ints(words(p.args), 12), g["list"] = ints(words(p.list), 8);
                json w = json::array();
                for (const float f : words(p.blend_weights)) if (w.size() < 32) w.push_back(f);
                g["weights"] = w;
                if (const auto b = shot->buffers.find(p.records); b != shot->buffers.end()) g["on_device"] = shot->on_device.contains(p.records);
                groups.push_back(std::move(g));
            }
            r["groups"] = groups;
        }
        if (!shot->probes.empty()) { // which piece, drawn alone without its alpha test, has the game's depth where ours lacks it
            std::vector<std::size_t> at;
            for (std::size_t i = 0; i < image[0].size(); ++i) if (std::memcmp(&image[0][i], &image[1][i], 4) != 0) at.push_back(i);
            std::vector<bool> found(at.size());
            json list = json::array();
            for (std::size_t p = 0; p < shot->probes.size(); ++p) {
                const auto probe = s.gpu.Read(static_cast<u32>(1 + shot->plain + p));
                u32 hits = 0, drawn = 0;
                const auto total = std::count_if(probe.begin(), probe.end(), [](float d) { return d != 1.f; });
                for (std::size_t i = 0; i < at.size(); ++i) {
                    drawn += probe[at[i]] != 1.f;
                    if (std::memcmp(&image[0][at[i]], &probe[at[i]], 4) == 0) ++hits, found[i] = true;
                }
                json j = shot->probes[p];
                j["the_games_depth"] = hits, j["covers"] = drawn, j["texels"] = total;
                list.push_back(std::move(j));
            }
            r["probes"] = {{"drawn", shot->probes.size()}, {"texels", at.size()}, {"explained", std::count(found.begin(), found.end(), true)}, {"covering", list}};
        }
        const std::size_t sections = shot->drawings[0].schedule->pass.packets.size(); // (one dump per kind of view)
        if (same.differing != 0 && s.dumps != 0 && sections != s.dumped_sections) {
            --s.dumps, s.dumped_sections = sections;
            for (std::size_t i = 0; i < image.size(); ++i) {
                const std::string name = fmt::format("{}/shot_{:03}_{}.f32", s.folder, shot->number, i == 0 ? "game" : i == 1 ? "ours" : i >= 3 ? "extra" : shot->control ? "control" : "whole");
                if (std::FILE* f = std::fopen(name.c_str(), "wb"); f != nullptr) {
                    std::fwrite(image[i].data(), 1, Gpu::ImageBytes(), f);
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
                if (Core::Vkb::FindBuffer(f.address, f.bytes, w)) {
                    shot->buffers[u.resource] = {w.buffer, w.offset, f.bytes};
                    if (w.device) shot->on_device.insert(u.resource);
                }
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
        if (!shot->probes.empty()) {
            u64 at = 0;
            for (const Packet& p : shot->drawings[0].schedule->pass.packets) {
                if (!p.records.valid()) continue;
                for (const Key& k : {p.records, p.list, p.args, p.blend_weights}) {
                    const auto x = k.valid() && !shot->copied.contains(k) ? b.buffer(k) : std::nullopt;
                    if (!x || at + x->bytes > Gpu::ImageBytes()) continue;
                    g.CopyOut(cmd, *x, g.Images() - 1, at);
                    shot->copied[k] = {at, x->bytes}, at += (x->bytes + 15) & ~15ull;
                }
            }
        }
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
/// Diagnosis of a difference (TLG_SHADOW_LIVE_PROBE: for how many views): pieces drawn alone with every texel kept. Nothing of it is compared as our view.
void Probes(Shot& shot, const Pass& pass, std::vector<Packet> packets, const ViewFacts& v, u32 images) {
    const auto add = [&](std::vector<Packet> some, json what) {
        if (some.empty() || 2 + shot.drawings.size() >= images) return;
        for (Packet& p : some) if (p.alpha_texture.valid()) p.alpha_test.reference = -1.f, p.alpha_test.floor = 0.f, p.alpha_test.dither = false;
        Pass one = pass;
        what["object"] = v.objects[shot.scene.ObjectOf(some[0].instance)].id, what["variant"] = static_cast<u32>(some[0].variant), what["packets"] = some.size();
        one.packets = std::move(some);
        auto d = MakeDrawing(shot.scene, std::move(one));
        if (!ok(d)) {
            shot.report["probe_refused"] = Text(std::get<Refusal>(d));
            return;
        }
        shot.drawings.push_back(std::get<Drawing>(std::move(d))), shot.probes.push_back(std::move(what));
    };
    std::vector<Packet> rigid, packed, cutout;
    for (const Packet& p : packets) {
        if (p.records.valid()) {
            add({p}, {{"what", p.source == DrawSource::AllInstances ? "group, all instances" : "group, the engine's list"}, {"instances", p.instances}});
            if (p.source == DrawSource::ProducerList) {
                Packet all = p;
                all.source = DrawSource::AllInstances, all.list = {}, all.args = {}, all.args_offset = 0;
                add({all}, {{"what", "group, all instead of the engine's list"}, {"instances", p.instances}});
            } else if (const auto& g = v.groups.at(v.objects[shot.scene.ObjectOf(p.instance)].group); true) {
                const auto key = [&](const BufferFact& f) {
                    for (const auto& [k, b] : shot.scene.buffers) if (b == f) return k;
                    return Key{};
                };
                Packet engine = p;
                engine.source = DrawSource::ProducerList, engine.list = key(g.list), engine.args = key(g.args), engine.args_offset = (u64{p.section} * 9 + v.pass) * 0x18;
                if (engine.list.valid() && engine.args.valid()) add({engine}, {{"what", "group, the engine's list instead of all"}, {"instances", p.instances}});
            }
        } else if (p.uv1_buffer.valid()) {
            add({p}, {{"what", "second uv set"}});
        } else {
            (p.variant == DepthVariant::RigidOpaque ? rigid : p.variant == DepthVariant::PackedOpaque ? packed : cutout).push_back(p);
        }
    }
    add(std::move(rigid), {{"what", "opaque"}}), add(std::move(packed), {{"what", "packed"}});
    for (std::size_t i = 0; i < cutout.size(); i += 12) add({cutout.begin() + i, cutout.begin() + std::min(i + 12, cutout.size())}, {{"what", "cutouts"}, {"from", i}});
}

// No references into the mutable pipeline vector on the resolver.
struct SunAlternative final : VStream::DepthChoice {
    CompareJob source;
    u32 layer{};
    std::vector<std::pair<PipelineKey,vk::Pipeline>> pipes;
    Bindings bound;
    PassTimer::Ticket time;
    bool injected{};
    bool Resolve() override {
        auto& shot=*source.shot;
        source.Prepare();
        bound=BindingsOf(shot,S().gpu);
        bound.pipeline=[this](const PipelineKey& k) {
            for(const auto& [key,handle]:pipes)if(k==key)return handle;
            return vk::Pipeline{};
        };
        std::string why;
        if(!Resolves(*shot.drawings.front().schedule,bound,why) || injected) {
            shot.report["event"]="fallback";
            shot.report["why"]=why.empty()?"injected":why;
            Write(shot.report);
            return false;
        }
        time=S().sunTimer.Take(layer);
        return true;
    }
    void Record(vk::CommandBuffer cb) override {
        auto& shot=*source.shot;
        auto& timer=S().sunTimer;
        std::vector<VStream::Use> uses;
        for(const auto& [k,x]:shot.buffers)uses.push_back(VStream::BufferUse(x.buffer,x.offset,x.bytes,false));
        for(const auto& [k,x]:shot.images)uses.push_back(VStream::ImageUse(x.image,k==shot.scene.atlas));
        VStream::BreakPass(cb);
        (void)VStream::Hazard(cb,uses,VStream::Agent::Graphics);
        timer.Start(cb,time);
        const auto missing=Encode(cb,shot.drawings.front().commands,bound);
        Vkb::Graphics::ForgetDrawState();
        timer.Mark(cb,time,1);
        timer.Finish(cb,time,2);
        shot.report["event"]="record";
        shot.report["missing"]=missing;
        shot.report["ticket"]=time.number;
        Write(shot.report);
    }
};
std::string StageSunDraw(const std::shared_ptr<Shot>& shot,u64 dsv,u32 layer) {
    auto& s=S();
    Vkb::Attachment target;
    if(!Vkb::AttachmentFor(dsv,vk::Format::eUndefined,{},target) || !target.view ||
       target.image!=shot->slot.image)return "stale depth";
    if(!s.timerMade){
        const auto& d=Core::Vkb::Device::Instance();
        if(auto why=s.sunTimer.Make(d.GetDevice(),d.GetAllocator(),d.GetPhysicalDevice().getProperties().limits.timestampPeriod))return why;
        s.timerMade=true;
    }
    auto job=std::make_shared<SunAlternative>();
    shot->images[shot->scene.atlas]={target.image,target.view,vk::ImageLayout::eGeneral};
    shot->report["n"]=shot->number;
    const auto& pass=shot->drawings.front().schedule->pass;
    for(const auto& p:pass.packets){
        const auto key=KeyOf(PipelineOf(pass,p));
        if(!std::ranges::any_of(job->pipes,[&](const auto& pair){return pair.first==key;}))
            job->pipes.emplace_back(key,s.gpu.Find(key));
    }
    job->layer=layer;
    job->source.shot=shot;
    job->injected=SunZ()==2 && (shot->number/2)%5==2;
    if(const auto why=VStream::StageDepthChoice(target.view,job))return why;
    return {};
}
std::string EnqueueCompare(const std::shared_ptr<Shot>& shot,u64 dsv_view,std::optional<u32> sun={}) {
    State& s=S();
    Scene& scene=shot->scene;
    // the device side
    if (!Core::Vkb::Device::Ready()) return "no device";
    const VkbVulkan::Instance& device = Core::Vkb::Device::Instance();
    if (const char* why = s.gpu.Make({device.GetDevice(), device.GetAllocator(), device.IsDepthClipEnableSupported(), SunZ()?0u:s.gpu_images})) return why;
    if (!Core::Vkb::ViewImageFor(dsv_view, shot->slot)) return "the slot's depth view is not known";
    const auto& slot = shot->slot;
    if (slot.width != Size || slot.height != Size || slot.samples != 1 || (slot.format != vk::Format::eD32Sfloat && slot.format != vk::Format::eD32SfloatS8Uint)) return "the slot does not match the selected square D32 target";
    if (sun && (slot.range.baseArrayLayer!=*sun || slot.range.layerCount!=1 ||
                slot.range.baseMipLevel || slot.format!=vk::Format::eD32Sfloat))
        return "wrong directional view";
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
    if(sun && SunZ())return StageSunDraw(shot,dsv_view,*sun);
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

std::string Compare(const std::shared_ptr<Shot>& shot, u32 view_type, u64 pass_block, u64 dsv_view, const std::array<u64, 16>& pass_samplers, const std::vector<EngineDraw>& draws) {
    State& s = S();
    ViewFacts& v = shot->facts;
    json& r = shot->report;
    v.pass = view_type, v.slot = view_type - 1;
    // our selection first: only what it picks is read further
    std::vector<std::size_t> casters;
    {
        Scene first;
        if (const auto bad = Import(v, first)) return "facts refused: " + Text(*bad);
        const auto sel = Select(first.snap, RequestOf(v, first));
        if (!ok(sel)) return "selection refused: " + Text(std::get<Refusal>(sel));
        for (const Key& k : std::get<Selection>(sel).casters) casters.push_back(first.ObjectOf(k));
    }
    std::set<u64> ours, theirs(shot->engine_selection.begin(), shot->engine_selection.end());
    for (const std::size_t i : casters) ours.insert(v.objects[i].id);
    u32 only_ours = 0, only_theirs = 0;
    for (const u64 o : ours) only_ours += !theirs.contains(o);
    for (const u64 o : theirs) only_theirs += !ours.contains(o);
    r["casters"] = {{"ours", ours.size()}, {"game", theirs.size()}, {"only_ours", only_ours}, {"only_game", only_theirs}};

    json moved_list = json::array();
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
            if (const auto it = shot->materials_early.find(sec.material); it != shot->materials_early.end()) {
                if (const MaterialFact& e = it->second; !Same(e, m)) { // (which values: an alpha edge that differs may come from here)
                    ++moved_materials;
                    json w = json::array();
                    for (std::size_t i = 0; e.constants && m.constants && i < e.constants->size(); ++i) {
                        if (std::memcmp(&(*e.constants)[i], &(*m.constants)[i], 4) != 0) w.push_back({i * 4, (*e.constants)[i], (*m.constants)[i]});
                    }
                    if (moved_list.size() < 16) moved_list.push_back({{"material", sec.material}, {"constants_then_now", w}, {"texture_moved", e.texture != m.texture}, {"columns_moved", e.columns != m.columns}});
                }
            }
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
    r["materials_moved"] = moved_list;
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
    r["samplers"] = samplers.size(), r["sampler_slots"] = [&] {
        std::map<std::string, u32> n; // slot -> draws whose sampler is the pass's own in that slot, or not
        for (const EngineDraw& d : draws) if (d.sampler != 0) ++n[fmt::format("{} {}", d.sampler_slot, d.sampler == pass_samplers[d.sampler_slot & 15] ? "the pass's" : "other")];
        return json(n);
    }();
    { // the two facts the replacement takes from elsewhere: a material's own program from its primitive, and which constants the game bound
        u32 own = 0, own_differ = 0, bound = 0, bound_differ = 0;
        json other = json::array();
        for (const EngineDraw& d : draws) {
            const auto m = v.materials.find(d.material);
            if (m == v.materials.end()) continue;
            if (m->second.Own()) {
                u64 vs = 0;
                (void)Guarded([&] { vs = OwnVertexShader(NativeGuest::R<u64>(d.record + 0x28)); });
                ++own, own_differ += vs != d.vs;
            }
            if (d.material_buffer == 0 || m->second.constants_from == 0) continue;
            const auto early = shot->materials_early.find(d.material);
            ++bound;
            if (d.material_buffer == m->second.constants_from) continue;
            ++bound_differ;
            if (other.size() < 24) other.push_back({{"material", d.material}, {"the_batches_one", early != shot->materials_early.end() && early->second.constants_from == d.material_buffer}});
        }
        r["own_program_from_primitive"] = {{"draws", own}, {"differ", own_differ}};
        r["material_buffer"] = {{"draws", bound}, {"not_the_one_we_read", bound_differ}, {"list", other}};
    }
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
        const ObjectFact& o = v.objects[scene.ObjectOf(p.instance)];
        by_section[{o.id, o.sections[p.section].id}] = &p;
    }
    json missing = json::array(), odd = json::array(), cells = json::array();
    std::map<std::string, u32> variants;
    std::set<const Packet*> drawn;
    u32 missing_count = 0, matrices = 0, matrices_differ = 0, state_differs = 0, range_differs = 0, texture_differs = 0, texture_slot = 0, unread = 0;
    float matrix_gap = 0;
    u32 late_worlds = 0;
    std::map<const Packet*, std::array<float, 16>> at_the_draw;
    u32 buffers_differ = 0, base_differs = 0;
    json buffer_list = json::array();
    std::map<std::string, u32> programs;
    for (const EngineDraw& d : draws) {
        u64 object = 0, primitive = 0;
        std::array<float, 16> matrix{};
        u32 base = 0;
        if (!Guarded([&] { object = NativeGuest::R<u64>(d.batch + 0x70), primitive = NativeGuest::R<u64>(d.record + 0x28), matrix = ReadBatchMatrix(d.batch), base = ReadBatchBase(d.batch); })) {
            ++unread;
            continue;
        }
        const auto [vs, ps] = hashes[d.record];
        if (vs == program::GroupRigid || vs == program::GroupBlend) { // (their programs read the pass's constants + 0x10, not the batch's)
            if (!Guarded([&] { for (std::size_t i = 0; i < 16; ++i) matrix[i] = NativeGuest::R<float>(pass_block + 0x10 + 4 * i); })) {
                ++unread;
                continue;
            }
        }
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
        if (!equal && v.camera) { // the same camera with the object's transform of this moment: a draw made after the next frame had moved the object
            std::array<float, 16> w{};
            if (Guarded([&] { w = ReadWorld(object); })) {
                Mat34 world{};
                std::array<float, 4> world_w{};
                for (std::size_t i = 0; i < 4; ++i) {
                    for (std::size_t c = 0; c < 3; ++c) world[4 * c + i] = w[4 * i + c];
                    world_w[i] = w[4 * i + 3];
                }
                const auto late = policy::ClipFromObject(*v.camera, world, world_w);
                bool same = true;
                for (std::size_t row = 0; row < 4; ++row) for (std::size_t col = 0; col < 4; ++col) same = same && std::memcmp(&late[4 * row + col], &matrix[4 * col + row], 4) == 0;
                late_worlds += same, at_the_draw[&p] = late;
            }
        }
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
        texture_differs += texture, base_differs += base != static_cast<u32>(p.base_vertex);
        // the buffers: each of ours must be one the game's vertex shader reads, and the other way round
        std::vector<std::pair<u32, BufferFact>> bound;
        const bool views_read = Guarded([&] { for (const auto& [slot, view] : d.vertex_views) bound.emplace_back(slot, View(view)); });
        std::vector<BufferFact> mine;
        for (const Key& k : {p.vertex_buffer, p.records, p.list, p.uv1_buffer, p.packed_ids, p.packed_matrices, p.blend_weights, p.cell_ids, p.cell_table}) {
            if (k.valid()) mine.push_back(scene.buffers.at(k));
        }
        const bool there = views_read && std::all_of(mine.begin(), mine.end(), [&](const BufferFact& b) { return std::any_of(bound.begin(), bound.end(), [&](const auto& g) { return g.second == b; }); });
        buffers_differ += !there;
        if ((!there || p.records.valid()) && buffer_list.size() < 40) {
            json g = json::array(), o = json::array();
            for (const auto& [slot, b] : bound) g.push_back({slot, b.address, b.bytes, b.stride});
            for (const BufferFact& b : mine) o.push_back({b.address, b.bytes, b.stride});
            buffer_list.push_back({{"object", object}, {"vs", fmt::format("{:08x}", vs)}, {"equal", there}, {"instances", p.instances}, {"args_offset", p.args_offset}, {"game_args_offset", d.args_offset}, {"base", p.base_vertex}, {"game_base", base}, {"indices", {p.first_index, p.index_count}}, {"section", p.section}, {"kind", d.kind}, {"game", g}, {"ours", o}});
        }
        if ((!equal || state != nullptr || range || texture) && odd.size() < 12) {
            odd.push_back({{"object", object}, {"vs", fmt::format("{:08x}", vs)}, {"ps", fmt::format("{:08x}", ps)}, {"matrix_equal", equal}, {"state", state != nullptr ? state : "same"}, {"range_equal", !range}, {"texture_equal", !texture}, {"texture_slot", d.texture_slot}});
        }
    }
    u32 extra = 0, extra_unexplained = 0;
    for (const Packet& p : plan.planned) {
        if (drawn.contains(&p)) continue;
        ++extra, extra_unexplained += !v.objects[scene.ObjectOf(p.instance)].may_skip;
    }
    r["draws"] = {{"game", draws.size()}, {"in_plan", drawn.size()}, {"not_in_plan", missing_count}, {"unread", unread}, {"plan_only", extra}, {"plan_only_unexplained", extra_unexplained},
                  {"matrices", matrices}, {"matrices_differ", matrices_differ}, {"matrix_gap", matrix_gap}, {"matrices_of_moved_objects", late_worlds}, {"state_differs", state_differs}, {"range_differs", range_differs},
                  {"texture_differs", texture_differs}, {"texture_not_slot_0", texture_slot}, {"programs", programs}, {"missing", missing}, {"odd", odd}};
    r["cell_columns"] = cells, r["buffers_differ"] = buffers_differ, r["base_vertex_differs"] = base_differs, r["buffers"] = buffer_list;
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

    if (two && moved_materials != 0) { // what the view is with the material values of the moment the frame was published
        ViewFacts early = v;
        for (auto& [id, m] : early.materials) {
            if (const auto it = shot->materials_early.find(id); it != shot->materials_early.end()) {
                const u32 program = m.own_vertex_program;
                m = it->second, m.own_vertex_program = program;
            }
        }
        Scene other;
        if (!Import(early, other)) {
            const auto chosen = Select(other.snap, RequestOf(early, other));
            const auto whole = ok(chosen) ? Describe(other.snap, std::get<Selection>(chosen), other.target) : Result<Pass>{std::get<Refusal>(chosen)};
            // (the same facts but for the values: the same packets in the same order; our keys of the compared scene are kept, only the values change)
            Pass then = pass;
            then.packets = plan.planned;
            if (ok(whole) && std::get<Pass>(whole).packets.size() == then.packets.size()) {
                for (std::size_t i = 0; i < then.packets.size(); ++i) then.packets[i].alpha_test = std::get<Pass>(whole).packets[i].alpha_test;
                if (auto d = MakeDrawing(scene, std::move(then)); ok(d)) shot->drawings.push_back(std::get<Drawing>(std::move(d))), shot->extra.push_back("materials_as_published");
            }
        }
    }
    if (two && !at_the_draw.empty()) { // and what it is with the transforms the moved objects have now: the game's own draws read them this late
        Pass late = pass;
        late.packets = plan.planned;
        for (std::size_t i = 0; i < late.packets.size(); ++i) {
            if (const auto it = at_the_draw.find(&plan.planned[i]); it != at_the_draw.end()) late.packets[i].clip_from_object = it->second;
        }
        if (auto d = MakeDrawing(scene, std::move(late)); ok(d)) shot->drawings.push_back(std::get<Drawing>(std::move(d))), shot->extra.push_back("transforms_as_at_the_draw");
    }
    shot->plain = shot->drawings.size();
    if (const auto& drew = shot->drawings[0].schedule->pass.packets; s.probes != 0 && !shot->control && std::any_of(drew.begin(), drew.end(), [](const Packet& p) { return p.records.valid(); })) {
        --s.probes;
        Probes(*shot, pass, std::vector<Packet>(drew), v, s.gpu_images);
    }

    return EnqueueCompare(shot,dsv_view);
}
} // namespace

bool On() {
    static const bool on = [] {
        const char* d = std::getenv("TLG_SHADOW_LIVE");
        return d != nullptr && *d != 0;
    }();
    return on;
}

// This comparison has no dependency on the spot worker, the Z scanner,
// or the list it generated. Only one private target is ever in flight.
void PublishSun(u64 scene,u64 node,u64 frameView,u32 layer) {
    if(!frameView || layer>=4) return;
    auto& s=S();
    {
        const std::scoped_lock lock{s.m};
        s.splits.erase(frameView); // a previous empty or cached view
        // The cull clears this word and sets 3 only for a refreshed split.
        if(!node || NativeGuest::R<u32>(node+0x6d0)!=3)return;
        static const auto only=EnvU64("TLG_M4_SUN_LAYER",4);
        if(only<4 && only!=layer)return;
        const auto n=s.sunSeen[layer]++;
        if(s.splits.size()>=16)return;
        if(SunZ()) {
            // Keep initial training, cached and partially populated work external.
            if(n<2)return;
        } else {
            if(s.number.load()>=s.cap || s.busy.load())return;
            // Near layers recur. Far layers can appear just once while loading.
            if(layer<2 && ((n%8)!=0 || (only>=4 && s.sunUsed[layer]>=s.cap/2)))return;
        }
    }
    auto shot=std::make_shared<Shot>();
    auto& facts=shot->facts;
    auto& report=shot->report;
    report={{"layer",layer},{"frame_view",frameView}};
    bool ready=false;
    using NativeGuest::R;
    if(!Guarded([&]{
        if(R<u32>(node+0x6d0)!=3 || R<u32>(scene+0x90)>65536 || R<u32>(node+0x190)>256 ||
           R<u32>(NativeGuest::Global(0x025de0c0))) return;
        facts.eye=R<std::array<float,3>>(node+0x150);
        facts.clip_from_world=R<std::array<float,16>>(node+0x10);
        facts.occluders=ReadOccluders(node);
        ReadHeads(scene,[&](u32 n){facts.objects.resize(n);},[&](u32 i)->ObjectFact&{return facts.objects[i];});
        ready=true;
    }) || !ready) {report["refused"]="scene read"; Write(report);return;}
    std::erase_if(facts.objects,[](const auto& obj){return obj.flags&0x8000u;});
    Scene heads;
    if(auto bad=Import(facts,heads)){report["refused"]=Text(*bad);Write(report);return;}
    auto sel=Select(heads.snap,RequestOf(facts,heads));
    if(!ok(sel)){report["refused"]=Text(std::get<Refusal>(sel));Write(report);return;}
    const auto& chosen=std::get<Selection>(sel).casters;
    if(chosen.empty())return;
    std::vector<ObjectFact> picked;
    for(auto k:chosen){
        const auto& obj=facts.objects.at(heads.ObjectOf(k));
        if(obj.detail_lists || obj.source || obj.section_count>4096){
            report["refused"]="unsupported section source";Write(report);return;
        }
        picked.push_back(obj);
    }
    facts.objects=std::move(picked);
    u32 torn=0;
    if(!Guarded([&]{
        for(auto& obj:facts.objects)ReadSections(obj.id,obj);
        torn=ReadAtBatches(frameView,facts);
    }) || torn){report["refused"]="material or batch read";Write(report);return;}
    // SplitView clears +0x290, the directional pass consumes list zero.
    if(facts.list_owner){report["refused"]="owner changed";Write(report);return;}
    facts.list_owner=2;
    report["casters"]=facts.objects.size();
    const std::scoped_lock lock{s.m};
    s.splits[frameView]=std::move(shot);
}

bool StageSun(u64 view,u32 layer) {
    auto& s=S();
    {
        const std::scoped_lock lock{s.m};
        const auto it=s.splits.find(view);
        if(it==s.splits.end() || it->second->report["layer"]!=layer)return false;
    }
    Vkb::Graphics::FlushBatch();
    return VStream::StageBegin();
}

void PollSun() {
    auto& s=S();
    if(s.timerMade)s.sunTimer.Poll([](u32 layer,std::span<const u64> ns){
        if(!ns.empty())Write({{"event","gpu"},{"layer",layer},{"ns",ns.front()}});
    });
}

void CompareSunDepth(u64 rd,u64 frameView,u64 target,u32 layer,bool cached) {
    auto& s=S();
    std::shared_ptr<Shot> shot;
    {
        const std::scoped_lock lock{s.m};
        const auto it=s.splits.find(frameView);
        if(it==s.splits.end()) {
            if(layer==3)std::fprintf(stderr,"S1-far missing publication view=%llu cache=%d\n",
                                    (unsigned long long)frameView,int(cached));
            return;
        }
        shot=std::move(it->second);
        s.splits.erase(it);
        // Cache preference with no cached image is still a full clear
        // and draw. A real restore never calls this function. Only
        // evaluate such a miss privately until it has its own proof.
        shot->report["cache_request"]=cached;
        if((cached && SunZ()) || !target || layer>=4)return;
        if(!SunZ() && (s.number.load()>=s.cap || s.busy.exchange(true)))return;
        ++s.sunUsed[layer];
        shot->number=++s.number;
    }
    const auto run=[&]()->std::string {
        auto& v=shot->facts;
        if(shot->report["layer"]!=layer || !v.camera)return "wrong layer or missing camera";
        u64 dsv{},sampler{};
        bool ready=false;
        using NativeGuest::R;
        if(!Guarded([&]{
            ViewFacts now;
            ReadCamera(frameView,now);
            if(!now.camera || std::memcmp(&*now.camera,&*v.camera,sizeof *v.camera)!=0 ||
               R<u32>(rd+0x4118)!=Size || R<u32>(frameView+0x794)!=layer)return;
            ReadAtPass(rd+0x2910,5+layer,v);
            v.slot=layer;
            dsv=R<u64>(target+0x10);
            sampler=R<u64>(R<u64>(rd+0x2d8)+0x1e28);
            ready=true;
        }) || !ready || !dsv)return "view, pass or extent changed";
        const auto look=Vkb::Aa::LookFor(0);
        if(sampler && (!Guarded([&]{shot->sampler=Vkb::SamplerFor(sampler,false,look.bias_q,look.aniso);}) ||
                       !shot->sampler))return "sampler unavailable";
        v.sampler=shot->sampler?1:0;
        Scene& scene=shot->scene;
        if(auto bad=Import(v,scene))return Text(*bad);
        auto sel=Select(scene.snap,RequestOf(v,scene));
        if(!ok(sel))return Text(std::get<Refusal>(sel));
        auto& chosen=std::get<Selection>(sel);
        if(chosen.casters.size()!=v.objects.size())return "selection changed";
        auto description=Describe(scene.snap,chosen,scene.target);
        if(!ok(description))return Text(std::get<Refusal>(description));
        auto& full=std::get<Pass>(description);
        if(full.packets.empty())return "empty candidate";
        shot->report["draw_count"]=full.packets.size();
        shot->report["group_count"]=v.groups.size();
        if(SunZ()){
            auto d=MakeDrawing(scene,std::move(full));
            if(!ok(d))return Text(std::get<Refusal>(d));
            shot->drawings.push_back(std::get<Drawing>(std::move(d)));
            return EnqueueCompare(shot,dsv,layer);
        }
        // Clear-only negative control in a second private render.
        auto control=full;
        control.packets.clear();
        shot->control=true;
        for(auto* pass:{&full,&control}){
            auto d=MakeDrawing(scene,std::move(*pass));
            if(!ok(d))return Text(std::get<Refusal>(d));
            shot->drawings.push_back(std::get<Drawing>(std::move(d)));
        }
        Vkb::Graphics::FlushBatch();
        return EnqueueCompare(shot,dsv,layer);
    };
    if(const auto why=run();!why.empty())GiveUp(*shot,why);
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
    if (State& w = S(); w.busy.load(std::memory_order_acquire)) { // the engine uses the frame view again: a view that still waits with it has lost its pass and must not take this frame's
        std::shared_ptr<Shot> lost;
        {
            const std::scoped_lock lock{w.m};
            if (w.batched && w.batched_view == frame_view) lost = std::move(w.batched), w.batched = nullptr;
        }
        if (lost) GiveUp(*lost, "its light pass never came here");
    }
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

void NoteSpot(u64 frame_view, u32 view_type, u64 pass_block, u64 dsv_view, const std::array<u64, 16>& pass_samplers, const std::vector<EngineDraw>& draws, u32 described, u32 not_issued, bool faulted) {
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
    // the light's camera must still be the one the batches were made with: else this pass is another frame's and nothing of ours belongs to it
    ViewFacts now;
    if (!Guarded([&] { ReadCamera(frame_view, now); }) || !now.camera || !shot->facts.camera || std::memcmp(&*now.camera, &*shot->facts.camera, sizeof *now.camera) != 0) {
        GiveUp(*shot, "the light view was set up again between its batches and this pass");
        return;
    }
    if (const std::string why = Compare(shot, view_type, pass_block, dsv_view, pass_samplers, draws); !why.empty()) GiveUp(*shot, why);
}
} // namespace Core::ShadowLive
