// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"
#include "shadow_live/capture.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <set>
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/native_skin_cpu.h"
#include "native/native_vkb.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_objects.h"
#include "geometry_live/capture.h"
#include "scene_replay/lighting_programs.h"
#include "scene_replay/recorder.h"
#include "shadow_live/facts_text.h"
#include "shadow_live/offline.h"
#include "shadow_live/reader.h"

namespace Core::ShadowCapture {
using namespace shadow;
using namespace shadow::live;
using namespace Core::ShadowLive;
using Core::SceneCapture::json;
using Core::SceneCapture::Recorder;
using NativeGuest::R;
namespace {
u64 EnvU64(const char* name, u64 fallback) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != 0 ? std::strtoull(v, nullptr, 0) : fallback;
}
template <class F>
bool Guarded(F&& fn) {
    return NativeDraw::GuardedCall([](void* p) { (*static_cast<std::remove_reference_t<F>*>(p))(); }, &fn);
}
struct Shot {
    std::shared_ptr<Core::SceneCapture::Frame> frame = std::make_shared<Core::SceneCapture::Frame>();
    u64 view{}, frame_view{};
    ViewFacts facts;
    std::vector<u64> selection;
    bool last{}; ///< of its burst
    std::vector<Core::SceneCapture::Wanted::Buffer> others; ///< vertices, indices and streams of the scene's other categories (for passes to come; the first frame of a burst)
};
struct State {
    const u64 after = EnvU64("TLG_SCENE_CAPTURE_AFTER", 60), casters = EnvU64("TLG_SCENE_CAPTURE_CASTERS", 200), frames = EnvU64("TLG_SCENE_CAPTURE_FRAMES", 6), bursts = EnvU64("TLG_SCENE_CAPTURE_BURSTS", 3),
              gap = EnvU64("TLG_SCENE_CAPTURE_GAP", 90);
    const bool loading = EnvU64("TLG_SCENE_CAPTURE_LOADING", 0) != 0; ///< the memory's first image is taken while the level loads, so the very first views of the scene can be had
    std::atomic<u64> views{0};
    u64 next{}, in_burst{}, burst{}, taken{}, populated{}; ///< the scene thread (NoteCull)
    bool started{};
    std::atomic<u64> last_pass{0}; ///< `views` when a light pass last came by: no burst begins while the verified path draws none
    std::mutex m;
    std::vector<std::shared_ptr<Shot>> culled, batched; ///< (m) frames overlap: the next one's cull comes before this one's pass
    u32 open{};                                         ///< (m) taken and not finished
    bool over{};
};
State& S() {
    static State* s = new State;
    return *s;
}
void Done(State& s) { // (s.m)
    if (--s.open == 0 && s.over) {
        Recorder::Instance().End({{"scene", "cave"}, {"category", "spotlight shadows: the scene's first light view, and the second as a further pass of the frame"}, {"bursts", s.bursts}, {"frames_a_burst", s.frames}, {"gap", s.gap}});
    }
}
void GiveUp(State& s, const std::shared_ptr<Shot>& shot, const std::string& why) {
    Recorder::Instance().GiveUp(shot->frame, why);
    const std::scoped_lock lock{s.m};
    Done(s);
}
template <class F>
void TakeOut(std::vector<std::shared_ptr<Shot>>& from, std::vector<std::shared_ptr<Shot>>& to, F&& which) { // (s.m)
    for (auto it = from.begin(); it != from.end();) {
        if (which(**it)) to.push_back(std::move(*it)), it = from.erase(it);
        else ++it;
    }
}
} // namespace

bool On() {
    return Core::SceneCapture::On();
}
void Hold() {
    const std::scoped_lock lock{S().m};
    ++S().open;
}
void Release() {
    const std::scoped_lock lock{S().m};
    Done(S());
}
void NoteCull(u64 scene) {
    State& s = S();
    u64 view = 0;
    u32 selected = 0;
    bool cached = true;
    if (!Guarded([&] {
            view = R<u64>(scene + 0x1bb38);
            cached = view == 0 || (R<u8>(R<u64>(R<u64>(view + 0x198)) + 0x238) & 8) != 0;
            if (!cached) selected = R<u32>(view + 0x1b8);
        }) || cached) {
        return;
    }
    const u64 seen = s.views.fetch_add(1, std::memory_order_relaxed) + 1;
    Recorder& r = Recorder::Instance();
    if (seen >= s.after && (s.loading || (selected >= s.casters && ++s.populated >= 30))) r.PrepareBase(); // (once the scene is there for a while: sooner, most of the memory would be kept twice)
    if (s.burst >= s.bursts || !r.BaseReady()) return;
    if (!s.started) {
        if (selected < s.casters) return;
        s.started = true, s.next = seen;
    }
    if (seen < s.next || (s.in_burst == 0 && seen - s.last_pass.load(std::memory_order_relaxed) > 2)) return;
    auto shot = std::make_shared<Shot>();
    shot->view = view, shot->last = s.in_burst + 1 == s.frames;
    shot->facts.frame = s.taken + 1;
    shot->frame->line = {{"n", s.taken}, {"burst", s.burst}, {"light_view_number", seen}, {"scene", scene}, {"view", view}};
    // the scene's second light view of the same frame (M2), the same way: one more pass of the frame, with its own facts, draws, buffers and picture
    std::shared_ptr<Shot> second;
    (void)Guarded([&] {
        const u64 next = R<u64>(view);
        if (next == 0 || (R<u8>(R<u64>(R<u64>(next + 0x198)) + 0x238) & 8) != 0) return;
        second = std::make_shared<Shot>();
        second->view = next, second->facts.frame = shot->facts.frame;
        second->frame->line = {{"n", s.taken}, {"pass", "second_light"}, {"burst", s.burst}, {"scene", scene}, {"view", next}};
    });
    ++s.taken;
    if (s.in_burst == 0) { // the skinning of the burst: the poses of its second frame and later are made from dispatches that are in the set
        static constexpr std::array<u64, 2> skinning{NativeSkinCpu::ShaderHash, NativeSkinCpu::ShaderHashWide};
        r.Tap(skinning);
        // the light the frame is lit with (M3, L0; only with TLG_SCENE_CAPTURE_WHOLE=1): tile cull, the three deferred passes, occlusion, fog volume
        static constexpr auto lighting = [] { std::array<u64, Core::SceneCapture::LightingPrograms.size() + 2> h{0x9c667237, 0x63375a84}; for (std::size_t i = 0; i < Core::SceneCapture::LightingPrograms.size(); ++i) h[i + 2] = Core::SceneCapture::LightingPrograms[i].hash; return h; }();
        r.TapWhole(lighting);
    }
    {
        const std::scoped_lock lock{s.m};
        s.open += second != nullptr ? 2 : 1;
        if (++s.in_burst == s.frames) s.in_burst = 0, ++s.burst, s.next = seen + s.gap;
        s.over = s.burst >= s.bursts;
    }
    const auto look = [&](Shot& x) {
        replay::TracedMemory memory;
        bool read = false;
        {
            const traced::Through through{memory};
            read = Guarded([&] { traced::ReadAtCull(scene, x.view, x.facts, x.selection); });
        }
        r.KeepMoment(*x.frame, "cull", memory);
        return read;
    };
    const bool read = look(*shot), read_second = second != nullptr && look(*second);
    if (s.taken % s.frames == 1 || s.frames == 1) {
        constexpr u64 Categories = 13; // (native_scene_cull.cpp: scene + 0x88 + 0x18 a category; 0 is the shot's own)
        for (u64 c = 1; c < Categories; ++c) {
            u32 n = 0;
            (void)Guarded([&] { n = std::min(R<u32>(scene + 0x90 + 0x18 * c), 65536u); });
            for (u32 i = 0; i < n; ++i) {
                ModelFact m;
                if (!Guarded([&] { m = ReadModel(ReadObject(R<u64>(R<u64>(scene + 0x88 + 0x18 * c) + 8ull * i)).model); })) continue;
                const auto add = [&](const BufferFact& b) { if (b.address != 0 && b.bytes != 0 && b.bytes < (64u << 20)) shot->others.push_back({b.address, b.bytes}); };
                add(m.vertices), add(m.indices);
                for (const BufferFact& b : m.streams) add(b);
            }
        }
    }
    r.TakeMemory(*shot->frame); // (the scene is locked: the engine's objects stand still)
    Core::GeometryCapture::NoteCull(scene, shot->frame->line["n"], shot->frame->line["burst"]);
    const auto keep = [&](std::shared_ptr<Shot> x, bool whole) {
        if (!whole) return GiveUp(s, x, "a read faulted at the cull");
        std::vector<std::shared_ptr<Shot>> never;
        {
            const std::scoped_lock lock{s.m};
            TakeOut(s.culled, never, [&](const Shot& y) { return y.view == x->view; });
            s.culled.push_back(std::move(x));
        }
        for (const auto& y : never) GiveUp(s, y, "its batches never came here");
    };
    keep(std::move(shot), read);
    if (second != nullptr) keep(std::move(second), read_second);
}
void NoteBatches(u64 view, u64 frame_view) {
    State& s = S();
    std::vector<std::shared_ptr<Shot>> never; // the engine uses a frame view again only when its passes are done: a shot that still waits with it has lost its pass,
    {                                         // and would take a later frame's (the first capture had such a burst: cave1)
        const std::scoped_lock lock{s.m};
        TakeOut(s.batched, never, [&](const Shot& x) { return x.frame_view == frame_view; });
    }
    for (const auto& x : never) GiveUp(s, x, "its light pass never came here");
    std::shared_ptr<Shot> shot;
    {
        const std::scoped_lock lock{s.m};
        const auto it = std::find_if(s.culled.begin(), s.culled.end(), [&](const auto& x) { return x->view == view; });
        if (it == s.culled.end()) return;
        shot = std::move(*it), s.culled.erase(it);
    }
    shot->frame_view = frame_view, shot->frame->line["frame_view"] = frame_view;
    replay::TracedMemory memory;
    u32 torn = 0;
    bool read = false;
    {
        const traced::Through through{memory};
        read = Guarded([&] { torn = traced::ReadAtBatches(frame_view, shot->facts); });
    }
    Recorder::Instance().KeepMoment(*shot->frame, "batches", memory);
    // The reader's own check against a material that is being replaced reads twice; through a trace both reads are one. So each is read once more directly:
    // none different proves that none was torn (a few different: replaced since, or torn, and then the replay's check against the game's matrices and draws decides)
    u32 differ = 0;
    for (const auto& [id, kept] : shot->facts.materials) {
        MaterialFact now;
        bool whole = false;
        if (!Guarded([&] { for (u32 t = 0; t < 4 && !whole; ++t) now = {}, whole = ReadMaterial(id, now); }) || !whole) { ++differ; continue; }
        now.own_vertex_program = kept.own_vertex_program;
        ViewFacts a, b;
        a.materials[id] = kept, b.materials[id] = now;
        differ += FactsText(a) != FactsText(b);
    }
    shot->frame->line["materials"] = {{"read", shot->facts.materials.size()}, {"torn", torn}, {"another_by_a_direct_read", differ}};
    if (!read) return GiveUp(s, shot, "a read faulted at the batches");
    const std::scoped_lock lock{s.m};
    s.batched.push_back(std::move(shot));
}
void NoteSpot(u64 frame_view, u32 view_type, u64 pass_block, u64 dsv_view, const std::array<u64, 16>& pass_samplers, const std::vector<EngineDraw>& draws, u32 not_issued, bool faulted) {
    State& s = S();
    s.last_pass.store(s.views.load(std::memory_order_relaxed), std::memory_order_relaxed);
    std::shared_ptr<Shot> shot;
    {
        const std::scoped_lock lock{s.m};
        const auto it = std::find_if(s.batched.begin(), s.batched.end(), [&](const auto& x) { return x->frame_view == frame_view; }); // (the oldest: passes come in order)
        if (it == s.batched.end()) return;
        shot = std::move(*it), s.batched.erase(it);
    }
    if (faulted) return GiveUp(s, shot, "the game's own run faulted");
    ViewFacts& v = shot->facts;
    ViewFacts now;
    if (!Guarded([&] { ReadCamera(frame_view, now); }) || !now.camera || !v.camera || std::memcmp(&*now.camera, &*v.camera, sizeof *now.camera) != 0) return GiveUp(s, shot, "the light view was set up again between its batches and this pass");
    json& line = shot->frame->line;
    Recorder& r = Recorder::Instance();
    replay::TracedMemory memory;
    bool read = false;
    {
        const traced::Through through{memory};
        read = Guarded([&] { traced::ReadAtPass(pass_block, view_type, v); });
    }
    r.KeepMoment(*shot->frame, "pass", memory);
    if (!read) return GiveUp(s, shot, "a read faulted at the pass");
    // the sampler: the pass's own pixel sampler 5 (what the cutout programs read)
    vk::SamplerCreateInfo info{};
    const auto look = Core::Vkb::Aa::LookFor(0);
    vk::Sampler sampler{};
    (void)Guarded([&] { sampler = Core::Vkb::SamplerFor(pass_samplers[5], false, look.bias_q, look.aniso); });
    v.sampler = sampler ? 1 : 0;
    if (sampler && Core::Vkb::SamplerInfoOf(sampler, info)) {
        line["sampler"] = {static_cast<u32>(info.magFilter), static_cast<u32>(info.minFilter), static_cast<u32>(info.mipmapMode), static_cast<u32>(info.addressModeU), static_cast<u32>(info.addressModeV), static_cast<u32>(info.addressModeW),
                           info.mipLodBias, info.anisotropyEnable != 0, info.maxAnisotropy, info.minLod, info.maxLod};
    }
    line["pass_block"] = pass_block, line["view_type"] = view_type;

    // the game's draws, by object and section; its programs by hash
    json game = json::array();
    std::unordered_map<u64, u64> hashes;
    u32 unread = 0;
    for (const EngineDraw& d : draws) {
        u64 object = 0, primitive = 0;
        std::array<float, 16> matrix{};
        if (!Guarded([&] {
                object = R<u64>(d.batch + 0x70), primitive = R<u64>(d.record + 0x28), matrix = ReadBatchMatrix(d.batch);
                for (const u64 sh : {d.vs, d.ps}) if (sh != 0 && !hashes.contains(sh)) hashes[sh] = ReadShaderHash(sh);
            })) {
            ++unread;
            continue;
        }
        if (const u32 vs = static_cast<u32>(hashes[d.vs]); vs == program::GroupRigid || vs == program::GroupBlend) { // (their programs read the pass's constants + 0x10)
            if (!Guarded([&] { matrix = R<std::array<float, 16>>(pass_block + 0x10); })) {
                ++unread;
                continue;
            }
        }
        std::array<u32, 16> bits{};
        std::memcpy(bits.data(), matrix.data(), sizeof bits);
        game.push_back({object, primitive, d.kind, d.first, d.count, d.args_offset, hashes[d.vs], hashes[d.ps], bits});
    }
    line["game"] = {{"draws", game.size()}, {"unread", unread}, {"described_not_issued", not_issued}, {"casters", shot->selection.size()}};
    shot->frame->texts.emplace_back("game_draws", game.dump());
    shot->frame->texts.emplace_back("game_selection", json(shot->selection).dump());
    shot->frame->texts.emplace_back("facts", FactsText(v));

    // our own plan of it now, as text: the replay must come to the same
    OfflineView plan;
    if (const std::string why = plan.Make(v); !why.empty()) line["plan_refused"] = why;
    else shot->frame->texts.emplace_back("commands", CommandsText(plan.commands));

    // what the device has: everything the casters read, in every frame; the other objects' buffers and textures once
    Core::SceneCapture::Wanted w;
    const std::set<u64> casting(plan.caster_objects.begin(), plan.caster_objects.end());
    for (const bool casts : {true, false}) {
        std::set<std::pair<u64, u64>> buffers;
        std::set<u64> textures;
        for (const ObjectFact& o : v.objects) {
            if (casting.contains(o.id) != casts) continue;
            const auto add = [&](const BufferFact& b) { if (b.address != 0 && b.bytes != 0 && b.bytes < (64u << 20)) buffers.emplace(b.address, b.bytes); };
            if (const auto m = v.models.find(o.model); m != v.models.end()) {
                add(m->second.vertices), add(m->second.indices);
                for (const BufferFact& b : m->second.streams) add(b);
            }
            if (const auto g = v.groups.find(o.group); g != v.groups.end()) add(g->second.records), add(g->second.list), add(g->second.args);
            for (const SectionFact& sec : o.sections) if (const auto m = v.materials.find(sec.material); m != v.materials.end() && m->second.texture != 0) textures.insert(m->second.texture);
        }
        for (const auto& [address, bytes] : buffers) (casts ? w.buffers : w.once_buffers).push_back({address, bytes});
        (casts ? w.textures : w.once_textures).assign(textures.begin(), textures.end());
    }
    w.once_buffers.insert(w.once_buffers.end(), shot->others.begin(), shot->others.end());
    w.reference_view = dsv_view, w.all_textures = shot->last;
    if (const std::string why = r.Finish(shot->frame, std::move(w)); !why.empty()) return GiveUp(s, shot, why);
    if (shot->last) r.Tap({}), r.TapWhole({});
    const std::scoped_lock lock{s.m};
    Done(s);
}
} // namespace Core::ShadowCapture
