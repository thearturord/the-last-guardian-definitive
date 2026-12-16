// SPDX-License-Identifier: GPL-2.0-or-later
// own: see own.h. Scene thread: object heads, camera and material values of the frame -> Input. Spot worker: the casters' details, the persistent scene,
// selection, plan, one job. Resolver: the buffers. Recording thread: the draws.
#include "shadow_live/own.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <nlohmann/json.hpp>
#include "native/native_debug_server.h"
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/native_shadow_census.h"
#include "native/native_vkb.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
#include "shadow_live/gpu.h"
#include "shadow_live/reader.h"

namespace Core::ShadowOwn {
using namespace shadow;
using namespace shadow::live;
using namespace Core::ShadowLive;
using json = nlohmann::json;
namespace VStream = Core::Vkb::Stream;
namespace {
using Clock = std::chrono::steady_clock;
u64 Since(Clock::time_point t) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count());
}
template <class F>
bool Guarded(F&& fn) {
    return NativeDraw::GuardedCall([](void* p) { (*static_cast<std::remove_reference_t<F>*>(p))(); }, &fn);
}
struct Meter {
    std::atomic<u64> ns{0}, n{0};
    void Add(u64 t) { ns.fetch_add(t, std::memory_order_relaxed), n.fetch_add(1, std::memory_order_relaxed); }
    [[nodiscard]] json Total() const { return {{"ns", ns.load()}, {"n", n.load()}}; } ///< (for windows: two reports subtracted)
    [[nodiscard]] json Mean() const { return n != 0 ? json(static_cast<double>(ns) / static_cast<double>(n) / 1000.0) : json(nullptr); }
};
/// One frame's light view as the scene thread saw it
struct Input {
    enum class State : u8 { Free, Writing, Published, Taken };
    State state{State::Free};
    u64 frame_view{}, serial{};
    ViewFacts facts;
    std::unordered_map<u64, MaterialFact> materials;
};
struct OwnState {
    std::mutex m; ///< the inputs' states, the material list, the refusals
    std::array<Input, 4> inputs;
    u64 serial{0};
    std::shared_ptr<const std::vector<u64>> known_materials; ///< of the last plan: their values are copied with the frame
    std::map<std::string, u64> refused;

    std::mutex worker; ///< everything below: one view at a time
    Mirror mirror;
    u64 frame{0};
    std::unordered_set<u64> last_casters;
    std::unordered_map<u64, std::pair<u64, u32>> shader_hash; ///< shader object -> its id and program hash
    Gpu gpu;
    vk::Format format{};

    Meter publish, details, sync, plan, device, total, prepare, encode, original;
    std::atomic<u64> published{0}, not_published{0}, views{0}, draws{0}, second_selection{0}, late_materials{0}, lost_buffers{0}, host_buffers{0}, edits{0};
};
OwnState& S() {
    static OwnState* s = new OwnState;
    return *s;
}
std::atomic<bool> g_live{true};

using Buffers = std::vector<std::pair<Key, BufferBinding>>;
/// Where a resource is in a job's list, by its index in the scene
struct Places {
    std::vector<u32> at; ///< + 1; 0: not in the list
    void Put(const Key& k, std::size_t place) {
        if (at.size() <= k.index) at.resize(k.index + 1, 0);
        at[k.index] = static_cast<u32>(place) + 1;
    }
    template <class V>
    [[nodiscard]] auto* Find(V& v, const Key& k) const {
        const u32 p = k.index < at.size() ? at[k.index] : 0;
        return p != 0 && p <= v.size() && v[p - 1].first == k ? &v[p - 1].second : nullptr;
    }
};
struct OwnJob final : VStream::Job {
    Schedule schedule;
    std::vector<Command> commands;
    std::vector<std::pair<Key, BufferFact>> wanted;
    Buffers buffers;
    std::vector<std::pair<Key, ImageBinding>> images;
    std::vector<std::pair<PipelineKey, vk::Pipeline>> pipelines;
    Places buffer_places, image_places;
    vk::PipelineLayout layout{};
    vk::Sampler sampler{};
    Key atlas{};
    u64 alignment{1};
    bool prepared{}, lost{};

    [[nodiscard]] u8 PassKind() const override { return 0; }
    /// The device's buffers of this moment of the stream (as a draw of the game's resolves its own)
    void Prepare() override {
        const auto t = Clock::now();
        prepared = true, lost = !Resolve(), S().prepare.Add(Since(t));
    }
    bool Resolve() {
        buffers.clear(), buffers.reserve(wanted.size());
        u64 host = 0;
        for (const auto& [k, f] : wanted) {
            Core::Vkb::BufferWindow w;
            if (!Core::Vkb::FindBuffer(f.address, f.bytes, w) || !w.buffer) return false;
            buffers.emplace_back(k, BufferBinding{w.buffer, w.offset, f.bytes}), host += !w.device;
        }
        S().host_buffers.fetch_add(host, std::memory_order_relaxed);
        return true;
    }
    [[nodiscard]] Bindings Bound() const {
        return {.buffer = [this](const Key& k) { const auto* b = buffer_places.Find(buffers, k); return b != nullptr ? std::optional{*b} : std::nullopt; },
                .image = [this](const Key& k) { const auto* i = image_places.Find(images, k); return i != nullptr ? std::optional{*i} : std::nullopt; },
                .sampler = [this](u32) { return sampler; },
                .pipeline = [this](const PipelineKey& k) {
                    const auto it = std::find_if(pipelines.begin(), pipelines.end(), [&](const auto& p) { return p.first == k; });
                    return it != pipelines.end() ? it->second : vk::Pipeline{};
                },
                .layout = layout, .storage_alignment = alignment};
    }
    void Run(vk::CommandBuffer cmd) override {
        if (!prepared) Prepare();
        const auto t = Clock::now();
        std::vector<VStream::Use> uses;
        uses.reserve(buffers.size() + images.size());
        const Bindings b = Bound();
        if (lost) { // a buffer went between the worker's check and here: the slot is cleared, the view is drawn again next frame
            S().lost_buffers.fetch_add(1, std::memory_order_relaxed);
        } else {
            for (const auto& [k, x] : buffers) uses.push_back(VStream::BufferUse(x.buffer, x.offset, x.bytes, false));
        }
        for (const auto& [k, x] : images) uses.push_back(VStream::ImageUse(x.image, k == atlas));
        VStream::BreakPass(cmd);
        (void)VStream::Hazard(cmd, uses);
        if (lost) std::erase_if(commands, [](const Command& c) { return !std::holds_alternative<cmd::Begin>(c) && !std::holds_alternative<cmd::Clear>(c) && !std::holds_alternative<cmd::End>(c); });
        Encode(cmd, commands, b);
        Core::Vkb::Graphics::ForgetDrawState(); // (the next draw of this recording sends its pipeline, state and set again)
        S().encode.Add(Since(t));
    }
};
struct CollectSink final : CommandSink {
    std::vector<Command>& to;
    explicit CollectSink(std::vector<Command>& t) : to(t) {}
    bool Submit(std::vector<Command>&& unit) override {
        to = std::move(unit);
        return true;
    }
};
std::string Text(const Refusal& r) {
    return std::string(CodeName(r.code)) + ": " + r.detail;
}

/// The caster's sections, model, materials and group. False: it is not the published object any more.
bool ReadDetails(OwnState& s, Input& in, std::size_t index) {
    ViewFacts& v = in.facts;
    ObjectFact& o = v.objects[index];
    if (!SameObject(o)) return false;
    ReadSections(o.id, o);
    if (!v.models.contains(o.model)) v.models[o.model] = ReadModel(o.model);
    for (const SectionFact& sec : o.sections) {
        if (sec.material == 0 || v.materials.contains(sec.material)) continue;
        MaterialFact m;
        if (const auto it = in.materials.find(sec.material); it != in.materials.end()) {
            m = it->second;
        } else { // (not known when the frame was published: read now, once whole)
            bool whole = false;
            for (u32 t = 0; t < 4 && !whole; ++t) m = {}, whole = ReadMaterial(sec.material, m);
            if (!whole) m.constants.reset();
            s.late_materials.fetch_add(1, std::memory_order_relaxed);
        }
        if (m.Own()) {
            if (const u64 vs = OwnVertexShader(sec.id); vs != 0) { // (0: the engine has not chosen its program yet: refused, its own path does that)
                auto& [id, hash] = s.shader_hash[vs];
                if (const u64 now = NativeGuest::R<u64>(vs + 0x10); hash == 0 || id != now) id = now, hash = static_cast<u32>(Core::ShadowCensus::ShaderHash(vs));
                m.own_vertex_program = hash;
            }
        }
        v.materials[sec.material] = m;
    }
    if (o.group != 0 && !v.groups.contains(o.group)) v.groups[o.group] = ReadGroup(o.group, v.pass);
    return true;
}

std::string DrawView(OwnState& s, Input& in, const PassIn& pass, Drawn& drawn) {
    ViewFacts& v = in.facts;
    v.pass = pass.view_type, v.slot = 0, v.models.clear(), v.materials.clear(), v.groups.clear();
    auto t = Clock::now();
    u64 sampler_object = 0;
    bool same = true;
    std::unordered_set<u64> casters;
    ViewFacts now;
    if (!Guarded([&] {
            ReadCamera(pass.frame_view, now);
            v.second_reference = NativeGuest::R<float>(pass.pass_block + 0x1a0);
            sampler_object = NativeGuest::R<u64>(pass.context + 0x1e28); // (pixel sampler 5, the one the cutout programs read: the pass's own, live14: 12,156 of 12,156 draws)
            for (std::size_t i = 0; i < v.objects.size() && same; ++i) if (s.last_casters.contains(v.objects[i].id)) same = ReadDetails(s, in, i);
        })) {
        return "a read faulted";
    }
    if (!now.camera || !v.camera || std::memcmp(&*now.camera, &*v.camera, sizeof *now.camera) != 0) return "the light view was set up again since the frame was published";
    if (!same) return "an object was replaced since the frame was published";
    v.sampler = sampler_object != 0 ? 1 : 0;
    s.details.Add(Since(t));

    // the scene, and who casts. A caster that was none last frame is read now and the scene made again
    Selection selection;
    for (u32 round = 0;; ++round) {
        t = Clock::now();
        v.frame = ++s.frame;
        if (const auto bad = s.mirror.Sync(v)) return "facts refused: " + Text(*bad);
        const auto& e = s.mirror.Last();
        s.edits.fetch_add(e.instances + e.meshes + e.materials, std::memory_order_relaxed);
        auto sel = Select(s.mirror.Get().snap, RequestOf(v, s.mirror.Get()));
        if (!ok(sel)) return "selection refused: " + Text(std::get<Refusal>(sel));
        selection = std::get<Selection>(std::move(sel));
        s.sync.Add(Since(t));
        bool missing = false;
        casters.clear();
        if (!Guarded([&] {
                for (const Key& k : selection.casters) {
                    const std::size_t i = s.mirror.Get().ObjectOf(k);
                    casters.insert(v.objects[i].id);
                    if (!v.objects[i].detailed) missing = true, same = same && ReadDetails(s, in, i);
                }
            })) {
            return "a read faulted";
        }
        if (!same) return "an object was replaced since the frame was published";
        if (!missing) break;
        if (round != 0) return "the selection does not settle";
        s.second_selection.fetch_add(1, std::memory_order_relaxed);
    }
    s.last_casters = std::move(casters);
    {
        auto list = std::make_shared<std::vector<u64>>();
        for (const auto& [id, m] : v.materials) list->push_back(id);
        const std::scoped_lock lock{s.m};
        s.known_materials = std::move(list);
    }

    t = Clock::now();
    const shadow::live::Scene& scene = s.mirror.Get();
    auto described = Describe(scene.snap, selection, scene.target); // (one section that cannot be drawn refuses the view)
    if (!ok(described)) return "plan refused: " + Text(std::get<Refusal>(described));
    Pass& drawing = std::get<Pass>(described);
    if (pass.leave_one_out && !drawing.packets.empty()) {
        drawing.packets.erase(std::max_element(drawing.packets.begin(), drawing.packets.end(), [](const Packet& a, const Packet& b) { return a.index_count < b.index_count; }));
    }
    auto compiled = Compile(std::move(drawing), scene.table, {.packets_per_span = 4096});
    if (!ok(compiled)) return "unit refused: " + Text(std::get<Refusal>(compiled));
    // A job takes its game queue where it is made. Untagged, it would run ahead of what is held for the graphics queue's submit: the readers of the slot of the
    // frame before among it (own1 to own3 did: 449 untagged draws)
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    auto job = std::make_unique<OwnJob>();
    job->schedule = std::get<Schedule>(std::move(compiled));
    Unit unit{job->schedule};
    for (u32 i = 0; i < job->schedule->spans.size(); ++i) {
        auto chunk = RecordSpan(job->schedule, i);
        if (!ok(chunk)) return "unit refused: " + Text(std::get<Refusal>(chunk));
        if (const auto bad = unit.Deliver(std::get<Chunk>(std::move(chunk)))) return "unit refused: " + Text(*bad);
    }
    CollectSink sink{job->commands};
    if (const auto bad = unit.Commit(sink, shadow::Live{1, scene.atlas})) return "unit refused: " + Text(*bad);
    s.plan.Add(Since(t));

    // the device side, still before anything is submitted
    t = Clock::now();
    if (!Core::Vkb::Device::Ready()) return "no device";
    const VkbVulkan::Instance& device = Core::Vkb::Device::Instance();
    Core::Vkb::ViewImage slot;
    Core::Vkb::Attachment target;
    if (!Core::Vkb::ViewImageFor(pass.dsv_view, slot) || !Core::Vkb::AttachmentFor(pass.dsv_view, vk::Format::eUndefined, {}, target) || !target.view) return "the slot's depth view is not known";
    if (slot.width != Gpu::Size || slot.height != Gpu::Size || slot.samples != 1 || (slot.format != vk::Format::eD32Sfloat && slot.format != vk::Format::eD32SfloatS8Uint)) return "the slot is not 2048 x 2048 D32";
    if (s.format != vk::Format{} && s.format != slot.format) return "the slot's format changed";
    s.format = slot.format;
    if (const char* why = s.gpu.Make({device.GetDevice(), device.GetAllocator(), device.IsDepthClipEnableSupported(), 0, slot.format})) return why;
    if (sampler_object != 0) {
        const auto look = Core::Vkb::Aa::LookFor(0);
        if (!Guarded([&] { job->sampler = Core::Vkb::SamplerFor(sampler_object, false, look.bias_q, look.aniso); })) return "the sampler could not be made";
    }
    job->layout = s.gpu.Layout(), job->atlas = scene.atlas, job->alignment = device.StorageMinAlignment();
    for (const Use& u : job->schedule->uses) { // (sorted by resource)
        if (u.stage == Stage::DepthTarget) {
            job->image_places.Put(u.resource, job->images.size()), job->images.emplace_back(u.resource, ImageBinding{target.image, target.view, vk::ImageLayout::eGeneral});
        } else if (u.stage == Stage::Pixel) {
            ImageBinding i{.layout = vk::ImageLayout::eGeneral};
            if (!Core::Vkb::ViewForCompute(scene.textures.at(u.resource), vk::ImageViewType::e2D, vk::CommandBuffer{}, i.view, &i.image)) return "an alpha texture has no 2D view";
            job->image_places.Put(u.resource, job->images.size()), job->images.emplace_back(u.resource, i);
        } else if (job->buffer_places.Find(job->wanted, u.resource) == nullptr) {
            job->buffer_places.Put(u.resource, job->wanted.size()), job->wanted.emplace_back(u.resource, scene.buffers.at(u.resource));
        }
    }
    for (const Packet& p : job->schedule->pass.packets) {
        const PipelineKey key = KeyOf(PipelineOf(job->schedule->pass, p));
        if (std::none_of(job->pipelines.begin(), job->pipelines.end(), [&](const auto& x) { return x.first == key; })) {
            s.gpu.MakePipeline(key), job->pipelines.emplace_back(key, s.gpu.Find(key));
        }
        drawn.triangles += p.index_count / 3 * (p.source == DrawSource::AllInstances ? p.instances : 1);
    }
    std::string why;
    if (!job->Resolve()) return "a buffer is not there";
    if (!Resolves(*job->schedule, job->Bound(), why)) return why;
    drawn.draws = static_cast<u32>(job->schedule->pass.packets.size());
    job->work = VStream::Work::Draw, job->weight = std::max(1u, drawn.draws);
    VStream::Enqueue(std::move(job));
    s.device.Add(Since(t));
    return {};
}
void Register() {
    static std::once_flag once;
    std::call_once(once, [] { Core::DebugServer::Register("/shadow_own", "the shadow scene's own spotlight pass (TLG_SHADOW_OWN): views drawn, refusals by reason, time per view", [](const auto&) { return Report().dump(2); }); });
}
} // namespace

bool On() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_SHADOW_OWN");
        return e != nullptr && (std::string_view{e} == "1" || std::string_view{e} == "check");
    }();
    return on;
}
bool CheckOn() {
    static const bool on = On() && std::string_view{std::getenv("TLG_SHADOW_OWN")} == "check";
    return on;
}
bool Live() {
    return On() && g_live.load(std::memory_order_relaxed);
}
void SetLive(bool on) {
    g_live.store(on, std::memory_order_relaxed);
}
void Publish(u64 scene, u64 view, u64 frame_view) {
    if (!Live()) return;
    Register();
    OwnState& s = S();
    const auto t = Clock::now();
    bool first = false, cached = true;
    if (!Guarded([&] {
            using NativeGuest::R;
            first = R<u64>(scene + 0x1bb38) == view;
            cached = first && (R<u8>(R<u64>(R<u64>(view + 0x198)) + 0x238) & 8) != 0;
        }) || !first || cached) {
        return;
    }
    Input* in = nullptr;
    std::shared_ptr<const std::vector<u64>> known;
    {
        const std::scoped_lock lock{s.m};
        for (Input& i : s.inputs) if (i.state == Input::State::Published && i.frame_view == frame_view) in = &i; // (its pass never came)
        for (Input& i : s.inputs) if (in == nullptr && i.state == Input::State::Free) in = &i;
        for (Input& i : s.inputs) if (i.state == Input::State::Published && (in == nullptr || (in->state == Input::State::Published && in->frame_view != frame_view && i.serial < in->serial))) in = &i;
        if (in == nullptr) {
            s.not_published.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        in->state = Input::State::Writing, known = s.known_materials;
    }
    in->materials.clear();
    const bool read = Guarded([&] { ReadViewHeads(scene, view, in->facts), ReadCamera(frame_view, in->facts); });
    if (read && known != nullptr) {
        for (const u64 id : *known) { // (one guard each: a material that is gone must not cost the others)
            MaterialFact m;
            bool whole = false;
            if (Guarded([&] { for (u32 n = 0; n < 4 && !whole; ++n) m = {}, whole = ReadMaterial(id, m); }) && whole) in->materials.emplace(id, m);
        }
    }
    const std::scoped_lock lock{s.m};
    in->state = read ? Input::State::Published : Input::State::Free;
    in->frame_view = frame_view, in->serial = ++s.serial;
    (read ? s.published : s.not_published).fetch_add(1, std::memory_order_relaxed);
    s.publish.Add(Since(t));
}
bool Draw(const PassIn& pass, Drawn& out) {
    OwnState& s = S();
    const auto t = Clock::now();
    out = {};
    Input* in = nullptr;
    {
        const std::scoped_lock lock{s.m};
        for (Input& i : s.inputs) {
            if (i.state != Input::State::Published || i.frame_view != pass.frame_view) continue;
            if (in != nullptr) (in->serial < i.serial ? *in : i).state = Input::State::Free;
            if (in == nullptr || in->serial < i.serial) in = &i;
        }
        if (in != nullptr) in->state = Input::State::Taken;
    }
    std::string why = "the frame was not published";
    if (in != nullptr) {
        const std::scoped_lock lock{s.worker};
        why = DrawView(s, *in, pass, out);
    }
    const std::scoped_lock lock{s.m};
    if (in != nullptr) in->state = Input::State::Free;
    if (!why.empty()) {
        ++s.refused[why], out = {};
        return false;
    }
    s.views.fetch_add(1, std::memory_order_relaxed), s.draws.fetch_add(out.draws, std::memory_order_relaxed);
    s.total.Add(Since(t));
    return true;
}
void NoteOriginal(u64 ns) {
    S().original.Add(ns);
}
json Report() {
    OwnState& s = S();
    json refused = json::object();
    {
        const std::scoped_lock lock{s.m};
        for (const auto& [why, n] : s.refused) refused[why] = n;
    }
    const auto per_view = [&](const std::atomic<u64>& a) { return s.views != 0 ? static_cast<double>(a) / static_cast<double>(s.views) : 0.0; };
    return {{"on", On()}, {"live", Live()}, {"check", CheckOn()}, {"published", s.published.load()}, {"not_published", s.not_published.load()}, {"views_drawn", s.views.load()},
            {"views_left_to_the_game", refused}, {"draws_per_view", per_view(s.draws)}, {"second_selection", s.second_selection.load()}, {"late_materials", s.late_materials.load()},
            {"lost_buffers", s.lost_buffers.load()}, {"host_buffers_per_view", per_view(s.host_buffers)}, {"records_edited_per_view", per_view(s.edits)},
            {"us_per_view", {{"scene_thread_publish", s.publish.Mean()}, {"worker_details", s.details.Mean()}, {"worker_scene_and_selection", s.sync.Mean()}, {"worker_plan", s.plan.Mean()},
                             {"worker_device", s.device.Mean()}, {"worker_total", s.total.Mean()}, {"resolver_buffers", s.prepare.Mean()}, {"recorder_encode", s.encode.Mean()},
                             {"worker_total_of_the_games_own_path", s.original.Mean()}}},
            {"totals", {{"publish", s.publish.Total()}, {"worker", s.total.Total()}, {"resolver", s.prepare.Total()}, {"encode", s.encode.Total()}, {"game_worker", s.original.Total()}}}};
}
} // namespace Core::ShadowOwn
