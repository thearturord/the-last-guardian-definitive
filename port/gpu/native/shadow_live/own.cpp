// SPDX-License-Identifier: GPL-2.0-or-later
// own: see own.h. Scene thread: object heads, camera and material values of the frame -> Input. Spot worker: the casters' details, the persistent scene,
// selection, plan, one job. Resolver: the buffers. Recording thread: the draws.
#include "shadow_live/own.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <nlohmann/json.hpp>
#include "native/native_c8.h"
#include "native/native_c8_view.h"
#include "native/native_debug_server.h"
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/native_shadow_census.h"
#include "native/native_test_delay.h"
#include "native/native_vkb.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
#include "shadow_live/gpu.h"
#include "shadow_live/live.h"
#include "shadow_live/reader.h"
#include "shadow_scene/hidden.h"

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
    bool owned{}; ///< the game has not prepared this view: ours must draw it
    u64 frame_view{}, serial{};
    ViewFacts facts;
    std::unordered_map<u64, MaterialFact> materials;
};
/// The casters of the last view drawn: the game's preparation of one of them in the same state is not needed
struct Drawable {
    struct Object {
        Signature as;
        bool prepare{}; ///< still prepared by the game: an instance group (its registration and upload feed other passes), or sections ours leaves out by rule
    };
    std::unordered_map<u64, Object> objects;
};
/// Occlusion queries of one measurement at a time, answered through host memory: the number of the measurement is written behind its answers
struct Probes {
    static constexpr u32 Most = 2048;
    vk::QueryPool pool{};
    VkBuffer host{};
    const u32* mapped{};
    bool tried{};
    u64 open{}; ///< the measurement on its way
    u32 count{};
    std::atomic<u64> not_drawn{0};
    void Make(vk::Device device, VmaAllocator allocator) {
        if (std::exchange(tried, true)) return;
        const auto [r, p] = device.createQueryPool({.queryType = vk::QueryType::eOcclusion, .queryCount = Most});
        if (r != vk::Result::eSuccess) return;
        const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = Most * 4 + 8, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo a{};
        a.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST, a.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, a.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VmaAllocation kept{};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(allocator, &ci, &a, &host, &kept, &info) != VK_SUCCESS || info.pMappedData == nullptr) return;
        std::memset(info.pMappedData, 0, Most * 4 + 8), mapped = static_cast<const u32*>(info.pMappedData), pool = p;
    }
    [[nodiscard]] bool Free() const { return pool && open == 0; }
    /// After the pass: the answers, then the number
    void Answer(vk::CommandBuffer cmd, u32 n, u64 number) const {
        const auto then = [&](vk::PipelineStageFlags2 stage, vk::AccessFlags2 access) {
            const vk::MemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite, .dstStageMask = stage, .dstAccessMask = access};
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &b});
        };
        cmd.copyQueryPoolResults(pool, 0, n, vk::Buffer{host}, 0, 4, vk::QueryResultFlagBits::eWait);
        then(vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
        cmd.updateBuffer(vk::Buffer{host}, Most * 4, 8, &number);
        then(vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
    }
    void Poll(HiddenSections& to) {
        if (open == 0) return;
        if (not_drawn.load(std::memory_order_acquire) == open) {
            to.Drop(std::exchange(open, 0));
        } else if (std::atomic_ref<const u64>(*reinterpret_cast<const u64*>(mapped + Most)).load(std::memory_order_acquire) == open) {
            to.Deliver(open, {mapped, count}), open = 0;
        }
    }
};
struct OwnState {
    std::mutex m; ///< the inputs' states, the material list, the refusals
    std::array<Input, 4> inputs;
    u64 serial{0};
    std::shared_ptr<const std::vector<u64>> known_materials; ///< of the last plan: their values are copied with the frame
    std::shared_ptr<const Drawable> drawable;                ///< of the last plan
    std::vector<json> checks;                                ///< check mode's notes
    std::atomic<bool> forget{false};                         ///< a view was refused half way: what is hidden is not known any more
    u32 streak{0};                                           ///< views drawn since the last one that was not
    std::map<std::string, u64> refused;

    std::mutex worker; ///< everything below: one view at a time
    Mirror mirror;
    u64 frame{0};
    std::unordered_set<u64> last_casters;
    std::vector<std::pair<std::size_t, u64>> caster_places; ///< their places in the object list, and names
    std::unordered_map<u64, Signature> signatures; ///< of the objects read for this view
    std::unordered_map<u64, std::pair<u64, u32>> shader_hash; ///< shader object -> its id and program hash
    Gpu gpu;
    vk::Format format{};
    HiddenSections hidden;
    Probes probes;
    std::unordered_map<u32, std::pair<Key, BufferBinding>> places; ///< by resource index: where the device has had it

    Meter preparation_theirs, preparation_ours, hand_over_theirs, hand_over_ours, take;
    std::atomic<u64> taken{0}, lost_views{0}, not_taken_new{0}, not_taken_changed{0}, not_taken_other{0}, still_prepared{0}, left_out{0}, rested{0}, woken{0}, edited_instances{0}, edited_meshes{0}, edited_materials{0}, left_out_triangles{0}, measuring{0};
    Meter plan_lists, plan_describe, plan_hidden, plan_compile;
    std::atomic<u64> rebuilt{0}, game_cull_ns{0}, game_cull_views{0};
    u64 late_then{~u64{0}}; ///< (worker) late_materials when the lists were made
    Meter publish, details, sync, plan, device, total, prepare, encode, original;
    std::atomic<u64> published{0}, not_published{0}, views{0}, draws{0}, second_selection{0}, late_materials{0}, lost_buffers{0}, host_buffers{0}, edits{0};
};
OwnState& S() {
    static OwnState* s = new OwnState;
    return *s;
}
std::atomic<bool> g_live{true};
std::atomic<u32> g_parts{[] { const char* e = std::getenv("TLG_SHADOW_PARTS"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : PartPreparation | PartHidden; }()};
constexpr u32 StreakToTake = 30; ///< views drawn in a row before the game stops preparing them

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
    struct Wanted { Key first; BufferFact second; u64 align{1}; };
    std::vector<Wanted> wanted;
    Buffers buffers;
    std::vector<std::pair<Key, ImageBinding>> images;
    std::vector<std::pair<PipelineKey, vk::Pipeline>> pipelines;
    Places buffer_places, image_places;
    vk::PipelineLayout layout{};
    vk::Sampler sampler{};
    Key atlas{};
    u64 alignment{1};
    bool prepared{}, lost{};
    u64 measure{}; ///< with `probes` queries
    u32 probes{};

    [[nodiscard]] u8 PassKind() const override { return 0; }
    /// The device's buffers of this moment of the stream (as a draw of the game's resolves its own)
    void Prepare() override {
        const auto t = Clock::now();
        prepared = true, lost = !Resolve(), S().prepare.Add(Since(t));
    }
    bool Resolve() {
        buffers.clear(), buffers.reserve(wanted.size());
        u64 host = 0;
        for (const auto& [k, f, align] : wanted) {
            Core::Vkb::BufferWindow w;
            if (!Core::Vkb::FindBuffer(f.address, f.bytes, w) || !w.buffer || w.offset % align != 0) return false;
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
                .layout = layout, .storage_alignment = alignment, .probes = S().probes.pool};
    }
    void Run(vk::CommandBuffer cmd) override {
        if (!prepared) Prepare();
        const auto t = Clock::now();
        if (lost) { // a buffer went between the worker's check and here: the slot keeps the shadow of the frame before
            S().lost_buffers.fetch_add(1, std::memory_order_relaxed);
            if (measure != 0) S().probes.not_drawn.store(measure, std::memory_order_release);
            return;
        }
        std::vector<VStream::Use> uses;
        uses.reserve(buffers.size() + images.size());
        for (const auto& [k, x] : buffers) uses.push_back(VStream::BufferUse(x.buffer, x.offset, x.bytes, false));
        for (const auto& [k, x] : images) uses.push_back(VStream::ImageUse(x.image, k == atlas));
        VStream::BreakPass(cmd);
        (void)VStream::Hazard(cmd, uses);
        if (measure != 0) cmd.resetQueryPool(S().probes.pool, 0, probes);
        Encode(cmd, commands, Bound());
        if (measure != 0) S().probes.Answer(cmd, probes, measure);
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
    s.signatures[o.id] = ReadSignature(o.id);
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

/// Check mode: where the game's own inputs, read again now that its pass has run, are not the published ones: the casters and their places in the slot
void NoteCheck(OwnState& s, const Input& in, const PassIn& pass, const Pass& drawing) {
    const ViewFacts& v = in.facts;
    const shadow::live::Scene& scene = s.mirror.Get();
    std::unordered_map<u64, std::array<float, 16>> theirs;
    std::map<u64, bool> material_moved;
    const bool read = Guarded([&] {
        using NativeGuest::R;
        const u64 list = R<u64>(pass.frame_view + 0x478);
        for (u32 i = 0, n = std::min(R<u32>(pass.frame_view + 0x480), 16384u); i < n; ++i) {
            const u64 batch = R<u64>(list + 8ull * i);
            theirs[R<u64>(batch + 0x70)] = ReadBatchMatrix(batch);
        }
        for (const auto& [id, m] : v.materials) {
            MaterialFact now;
            if (m.constants && ReadMaterial(id, now) && now.constants) material_moved[id] = std::memcmp(&*now.constants, &*m.constants, sizeof *m.constants) != 0;
        }
    });
    const auto place = [&](const ObjectFact& o) { // its box in the slot's texels
        std::array<float, 4> at{1e9f, 1e9f, -1e9f, -1e9f};
        for (u32 c = 0; c < 8; ++c) {
            const Vec3 p{o.box[(c & 1) != 0 ? 4 : 0], o.box[(c & 2) != 0 ? 5 : 1], o.box[(c & 4) != 0 ? 6 : 2]};
            const auto clip = [&](std::size_t k) { return p[0] * v.clip_from_world[k] + p[1] * v.clip_from_world[4 + k] + p[2] * v.clip_from_world[8 + k] + v.clip_from_world[12 + k]; };
            const float x = (clip(0) / clip(3) * 0.5f + 0.5f) * 2048.f, y = (0.5f - clip(1) / clip(3) * 0.5f) * 2048.f;
            at = {std::min(at[0], x), std::min(at[1], y), std::max(at[2], x), std::max(at[3], y)};
        }
        return json{static_cast<int>(at[0]), static_cast<int>(at[1]), static_cast<int>(at[2]), static_cast<int>(at[3])};
    };
    json matrices = json::array(), materials = json::array();
    std::unordered_set<u64> seen;
    for (const Packet& p : drawing.packets) {
        const ObjectFact& o = v.objects[scene.ObjectOf(p.instance)];
        if (const auto it = material_moved.find(scene.materials.at(p.material)); it != material_moved.end() && it->second && p.alpha_texture.valid()) materials.push_back(place(o));
        const auto it = theirs.find(o.id);
        if (o.group != 0 || it == theirs.end() || !seen.insert(o.id).second) continue;
        float gap = 0;
        for (std::size_t r = 0; r < 4; ++r) for (std::size_t c = 0; c < 4; ++c) gap = std::max(gap, std::fabs(p.clip_from_object[4 * r + c] - it->second[4 * c + r]));
        if (gap != 0) matrices.push_back({{"place", place(o)}, {"gap", gap}, {"posed", p.posed}});
    }
    const std::scoped_lock lock{s.m};
    s.checks.push_back({{"seq", pass.check}, {"read", read}, {"control", pass.leave_one_out}, {"moved_in_the_games_constants", std::move(matrices)}, {"materials_moved", std::move(materials)}});
    if (s.checks.size() > 96) s.checks.erase(s.checks.begin());
}

std::string DrawView(OwnState& s, Input& in, const PassIn& pass, Drawn& drawn) {
    ViewFacts& v = in.facts;
    v.pass = pass.view_type, v.slot = 0, v.models.clear(), v.materials.clear(), v.groups.clear();
    s.signatures.clear(), s.probes.Poll(s.hidden);
    const bool hide = (g_parts.load(std::memory_order_relaxed) & PartHidden) != 0;
    if (s.forget.exchange(false, std::memory_order_relaxed) || !hide) s.hidden.Forget();
    std::shared_ptr<const Drawable> before;
    {
        const std::scoped_lock lock{s.m};
        before = s.drawable;
    }
    v.second_reference = pass.second_reference;
    v.sampler = pass.sampler_object != 0 ? 1 : 0; // (pixel sampler 5, the one the cutout programs read: the pass's own, live14: 12,156 of 12,156 draws)
    struct Measuring { // (a measurement that is not drawn gives no answer)
        OwnState& s;
        u64 number{};
        ~Measuring() { if (number != 0) s.hidden.Drop(number); }
    } measuring{s};
    u32 probes = 0;
    Pass drawing;
    std::shared_ptr<Drawable> drawable;
    auto t = Clock::now();
    for (bool may_rest = hide && before != nullptr;; may_rest = false) { // (the second time only when something in front of a resting caster changed)
        t = Clock::now();
        // casters all of whose sections are hidden, and which are what they were: not read, not described
        const auto& hidden = s.hidden.Resting();
        std::unordered_set<u64> rests;
        bool same = true;
        std::unordered_set<u64> casters;
        ViewFacts now;
        if (!Guarded([&] {
                ReadCamera(pass.frame_view, now);
                // (last frame's casters, by their places in the list; when the list changed, by name)
                const bool placed = std::all_of(s.caster_places.begin(), s.caster_places.end(), [&](const auto& x) { return x.first < v.objects.size() && v.objects[x.first].id == x.second; });
                if (!placed) {
                    s.caster_places.clear();
                    for (std::size_t i = 0; i < v.objects.size(); ++i) if (s.last_casters.contains(v.objects[i].id)) s.caster_places.emplace_back(i, v.objects[i].id);
                }
                for (std::size_t at = 0; at < s.caster_places.size() && same; ++at) {
                    const std::size_t i = s.caster_places[at].first;
                    const ObjectFact& o = v.objects[i];
                    if (at + 8 < s.caster_places.size()) PrefetchObject(s.caster_places[at + 8].second), Prefetch(v.objects[s.caster_places[at + 8].first].section_list);
                    if (o.detailed) continue;
                    if (may_rest && !hidden.empty()) {
                        const Key k = s.mirror.KeyOf(o.id);
                        const auto it = hidden.find(k.index);
                        if (it != hidden.end() && it->second == k && before->objects.contains(o.id) && s.mirror.Unchanged(o, in.materials)) {
                            rests.insert(o.id);
                            continue;
                        }
                    }
                    same = ReadDetails(s, in, i);
                }
            })) {
            return "a read faulted";
        }
        if (!now.camera || !v.camera || std::memcmp(&*now.camera, &*v.camera, sizeof *now.camera) != 0) return "the light view was set up again since the frame was published";
        if (!same) return "an object was replaced since the frame was published";
        s.details.Add(Since(t));

        // the scene, and who casts. A caster that was none last frame is read now and the scene made again
        Selection selection;
        for (u32 round = 0;; ++round) {
            t = Clock::now();
            v.frame = ++s.frame;
            if (const auto bad = s.mirror.Sync(v)) return "facts refused: " + Text(*bad);
            const auto& e = s.mirror.Last();
            s.edits.fetch_add(e.instances + e.meshes + e.materials, std::memory_order_relaxed);
            s.edited_instances.fetch_add(e.instances, std::memory_order_relaxed), s.edited_meshes.fetch_add(e.meshes, std::memory_order_relaxed), s.edited_materials.fetch_add(e.materials, std::memory_order_relaxed);
            auto sel = Select(s.mirror.Get().snap, RequestOf(v, s.mirror.Get()));
            if (!ok(sel)) return "selection refused: " + Text(std::get<Refusal>(sel));
            selection = std::get<Selection>(std::move(sel));
            s.sync.Add(Since(t));
            bool missing = false;
            casters.clear(), s.caster_places.clear();
            if (!Guarded([&] {
                    for (const Key& k : selection.casters) {
                        const std::size_t i = s.mirror.Get().ObjectOf(k);
                        casters.insert(v.objects[i].id), s.caster_places.emplace_back(i, v.objects[i].id);
                        if (!v.objects[i].detailed && !rests.contains(v.objects[i].id)) missing = true, same = same && ReadDetails(s, in, i);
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

        t = Clock::now();
        const shadow::live::Scene& made = s.mirror.Get();
        std::vector<Key> resting;
        for (const Key& k : selection.casters) if (!rests.empty() && rests.contains(v.objects[made.ObjectOf(k)].id)) resting.push_back(k);
        // what Take compares with, and which materials the next frame publishes: made again only when a caster is new, gone or another than it was
        const bool known = before != nullptr && before->objects.size() == selection.casters.size() && s.late_materials.load(std::memory_order_relaxed) == s.late_then &&
                           std::all_of(s.caster_places.begin(), s.caster_places.end(), [&](const auto& x) {
                               const auto it = before->objects.find(x.second);
                               return it != before->objects.end() && (rests.contains(x.second) || it->second.as == s.signatures[x.second]);
                           });
        if (!known) {
            drawable = std::make_shared<Drawable>();
            drawable->objects.reserve(selection.casters.size());
            std::set<u64> materials;
            for (const auto& [id, m] : v.materials) materials.insert(id);
            for (const auto& [at, id] : s.caster_places) {
                if (!rests.contains(id)) {
                    drawable->objects[id] = {s.signatures[id], v.objects[at].group != 0};
                    continue;
                }
                drawable->objects[id] = before->objects.at(id);
                for (const SectionFact& x : s.mirror.FactOf(id)->sections) materials.insert(x.material);
            }
            s.late_then = s.late_materials.load(std::memory_order_relaxed), s.rebuilt.fetch_add(1, std::memory_order_relaxed);
            auto list = std::make_shared<std::vector<u64>>(materials.begin(), materials.end());
            const std::scoped_lock lock{s.m};
            s.known_materials = std::move(list);
        }
        s.plan_lists.Add(Since(t));
        auto part = Clock::now();
        if (!resting.empty()) std::erase_if(selection.casters, [&](const Key& k) { return rests.contains(v.objects[made.ObjectOf(k)].id); });
        auto described = Describe(made.snap, selection, made.target); // (one section that cannot be drawn refuses the view)
        if (!ok(described)) return "plan refused: " + Text(std::get<Refusal>(described));
        drawing = std::get<Pass>(std::move(described));
        if (!known) for (const Skipped& x : drawing.skipped) drawable->objects[v.objects[made.ObjectOf(x.instance)].id].prepare = true;
        s.plan_describe.Add(Since(part)), part = Clock::now();
        if (pass.check != ~u64{0}) NoteCheck(s, in, pass, drawing);
        if (!hide) break;
        const auto o = s.hidden.Apply(drawing, s.probes.Free() && !pass.leave_one_out, resting);
        if (o.again) {
            s.woken.fetch_add(1, std::memory_order_relaxed);
            if (!may_rest) return "the resting casters do not settle";
            continue;
        }
        measuring.number = o.measure, probes = o.probes;
        s.left_out.fetch_add(o.left_out, std::memory_order_relaxed), s.left_out_triangles.fetch_add(o.left_out_indices / 3, std::memory_order_relaxed), s.measuring.fetch_add(o.measure != 0, std::memory_order_relaxed);
        s.rested.fetch_add(resting.size(), std::memory_order_relaxed);
        s.plan_hidden.Add(Since(part));
        break;
    }
    const shadow::live::Scene& scene = s.mirror.Get();
    if (pass.leave_one_out && !drawing.packets.empty()) {
        drawing.packets.erase(std::max_element(drawing.packets.begin(), drawing.packets.end(), [](const Packet& a, const Packet& b) { return a.index_count < b.index_count; }));
    }
    const auto compile = Clock::now();
    auto compiled = Compile(std::move(drawing), scene.table, {.packets_per_span = 4096});
    if (!ok(compiled)) return "unit refused: " + Text(std::get<Refusal>(compiled));
    // A job takes its game queue where it is made. Untagged, it would run ahead of what is held for the graphics queue's submit: the readers of the slot of the
    // frame before among it (own1 to own3 did: 449 untagged draws)
    s.plan_compile.Add(Since(compile));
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
    s.probes.Make(device.GetDevice(), device.GetAllocator());
    if (pass.sampler_object != 0) {
        const auto look = Core::Vkb::Aa::LookFor(0);
        if (!Guarded([&] { job->sampler = Core::Vkb::SamplerFor(pass.sampler_object, false, look.bias_q, look.aniso); })) return "the sampler could not be made";
    }
    job->layout = s.gpu.Layout(), job->atlas = scene.atlas, job->alignment = device.StorageMinAlignment();
    for (const Use& u : job->schedule->uses) { // (sorted by resource)
        if (u.stage == Stage::DepthTarget) {
            job->image_places.Put(u.resource, job->images.size()), job->images.emplace_back(u.resource, ImageBinding{target.image, target.view, vk::ImageLayout::eGeneral});
        } else if (u.stage == Stage::Pixel) {
            ImageBinding i{.layout = vk::ImageLayout::eGeneral};
            if (!Core::Vkb::ViewForCompute(scene.textures.at(u.resource), vk::ImageViewType::e2D, vk::CommandBuffer{}, i.view, &i.image)) return "an alpha texture has no 2D view";
            job->image_places.Put(u.resource, job->images.size()), job->images.emplace_back(u.resource, i);
        } else {
            if (job->wanted.empty() || !(job->wanted.back().first == u.resource)) job->buffer_places.Put(u.resource, job->wanted.size()), job->wanted.push_back({u.resource, scene.buffers.at(u.resource)});
            u64& align = job->wanted.back().align;
            align = std::max(align, u.stage == Stage::Vertex ? job->alignment : u.stage == Stage::Index ? u64{2} : u64{4});
        }
    }
    for (const Packet& p : job->schedule->pass.packets) {
        const PipelineKey key = KeyOf(PipelineOf(job->schedule->pass, p));
        if (std::none_of(job->pipelines.begin(), job->pipelines.end(), [&](const auto& x) { return x.first == key; })) {
            s.gpu.MakePipeline(key), job->pipelines.emplace_back(key, s.gpu.Find(key));
        }
        if (p.probe == 0) drawn.triangles += p.index_count / 3 * (p.source == DrawSource::AllInstances ? p.instances : 1);
    }
    // (a buffer the device has had before is looked up once, by the resolver; a new one here as well, while the view can still be refused)
    for (const auto& w : job->wanted) {
        auto& [k, x] = s.places[w.first.index];
        if (!(k == w.first)) {
            Core::Vkb::BufferWindow at;
            if (!Core::Vkb::FindBuffer(w.second.address, w.second.bytes, at) || !at.buffer) return "a buffer is not there";
            k = w.first, x = {at.buffer, at.offset, w.second.bytes};
        }
        job->buffers.emplace_back(k, x);
    }
    std::string why;
    if (!Resolves(*job->schedule, job->Bound(), why)) {
        s.places.clear();
        return why;
    }
    drawn.draws = static_cast<u32>(job->schedule->pass.packets.size()) - probes;
    job->work = VStream::Work::Draw, job->weight = std::max(1u, drawn.draws);
    if (measuring.number != 0) job->measure = s.probes.open = std::exchange(measuring.number, 0), job->probes = s.probes.count = probes;
    VStream::Enqueue(std::move(job));
    {
        const std::scoped_lock lock{s.m};
        if (drawable != nullptr) s.drawable = std::move(drawable);
    }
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
void SetParts(u32 bits) {
    g_parts.store(bits, std::memory_order_relaxed);
}
bool Take(u64 scene, u64 view, u64 frame_view, std::vector<u64>& rest) {
    rest.clear();
    OwnState& s = S();
    if (!Live() || CheckOn() || (g_parts.load(std::memory_order_relaxed) & PartPreparation) == 0 || Core::ShadowCensus::On() || Core::ShadowLive::On() || Core::TestDelay::ExtraFrames() != 0 || Core::C8::View::On() ||
        Core::C8::PassOn(Core::C8::Pass::Spot)) {
        return false; // (the others need the game's preparation)
    }
    const auto t = Clock::now();
    std::shared_ptr<const Drawable> known;
    {
        const std::scoped_lock lock{s.m};
        if (s.streak < StreakToTake || s.drawable == nullptr) return false;
        known = s.drawable;
    }
    bool mine = false, first = false;
    u32 fresh = 0, changed = 0;
    const bool read = Guarded([&] {
        using NativeGuest::R;
        first = R<u64>(scene + 0x1bb38) == view;
        if (!first || (R<u8>(R<u64>(R<u64>(view + 0x198)) + 0x238) & 8) != 0 || !ReadPlainView(frame_view)) return;
        const u64 list = R<u64>(view + 0x1b0);
        const u32 n = R<u32>(view + 0x1b8);
        for (u32 i = 0; i < n; ++i) {
            if (i + 8 < n) PrefetchObject(R<u64>(list + 16ull * (i + 8)));
            const u64 o = R<u64>(list + 16ull * i);
            const auto it = known->objects.find(o);
            if (it == known->objects.end()) ++fresh;
            else if (!(it->second.as == ReadSignature(o))) ++changed;
            else if (it->second.prepare) rest.push_back(o);
        }
        mine = fresh == 0 && changed == 0;
    });
    mine = mine && read;
    if (read && !first) return false;
    (mine ? s.taken : fresh != 0 ? s.not_taken_new : changed != 0 ? s.not_taken_changed : s.not_taken_other).fetch_add(1, std::memory_order_relaxed);
    if (mine) s.still_prepared.fetch_add(rest.size(), std::memory_order_relaxed);
    s.take.Add(Since(t));
    return mine;
}
bool Owns(u64 frame_view) {
    OwnState& s = S();
    const std::scoped_lock lock{s.m};
    return std::any_of(s.inputs.begin(), s.inputs.end(), [&](const Input& i) { return i.state == Input::State::Published && i.owned && i.frame_view == frame_view; });
}
bool Publish(u64 scene, u64 view, u64 frame_view, bool taken) {
    if (!taken && !Live()) return false;
    Register();
    OwnState& s = S();
    const auto t = Clock::now();
    bool first = false, cached = true;
    if (!Guarded([&] {
            using NativeGuest::R;
            first = R<u64>(scene + 0x1bb38) == view;
            cached = first && (R<u8>(R<u64>(R<u64>(view + 0x198)) + 0x238) & 8) != 0;
        }) || !first || cached) {
        return false;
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
            return false;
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
    in->frame_view = frame_view, in->serial = ++s.serial, in->owned = taken;
    (read ? s.published : s.not_published).fetch_add(1, std::memory_order_relaxed);
    s.publish.Add(Since(t));
    return read;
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
        if (in != nullptr && in->owned) s.lost_views.fetch_add(1, std::memory_order_relaxed), why = "LOST, the slot kept the frame before: " + why;
        ++s.refused[why], out = {}, s.streak = 0;
        if (in != nullptr) s.forget.store(true, std::memory_order_relaxed);
        return false;
    }
    ++s.streak;
    s.views.fetch_add(1, std::memory_order_relaxed), s.draws.fetch_add(out.draws, std::memory_order_relaxed);
    s.total.Add(Since(t));
    return true;
}
void NotePreparation(u64 ns, bool taken) {
    (taken ? S().preparation_ours : S().preparation_theirs).Add(ns);
}
void AddGameCull(u64 ns, u64 views) {
    S().game_cull_ns.fetch_add(ns, std::memory_order_relaxed), S().game_cull_views.fetch_add(views, std::memory_order_relaxed);
}
void NoteHandOver(u64 ns, bool taken) {
    (taken ? S().hand_over_ours : S().hand_over_theirs).Add(ns);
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
    json hidden;
    {
        const std::scoped_lock lock{s.worker};
        const auto& n = s.hidden.Now();
        hidden = {{"holds", n.holds}, {"still", n.still}, {"hidden", n.hidden}, {"witnesses", n.witnesses}, {"measured", n.measured}, {"delivered", n.delivered}, {"dropped", n.dropped}, {"broken", n.broken}};
    }
    json checks = json::array();
    {
        const std::scoped_lock lock{s.m};
        checks = s.checks;
    }
    const auto per_view = [&](const std::atomic<u64>& a) { return s.views != 0 ? static_cast<double>(a) / static_cast<double>(s.views) : 0.0; };
    return {{"on", On()}, {"live", Live()}, {"check", CheckOn()}, {"published", s.published.load()}, {"not_published", s.not_published.load()}, {"views_drawn", s.views.load()},
            {"views_left_to_the_game", refused}, {"draws_per_view", per_view(s.draws)}, {"second_selection", s.second_selection.load()}, {"late_materials", s.late_materials.load()}, {"lists_made", s.rebuilt.load()},
            {"lost_buffers", s.lost_buffers.load()}, {"host_buffers_per_view", per_view(s.host_buffers)}, {"records_edited_per_view", {{"all", per_view(s.edits)}, {"instances", per_view(s.edited_instances)}, {"meshes", per_view(s.edited_meshes)}, {"materials", per_view(s.edited_materials)}}},
            {"parts", g_parts.load()}, {"taken", s.taken.load()}, {"lost_views", s.lost_views.load()}, {"still_prepared_objects_per_taken_view", s.taken != 0 ? static_cast<double>(s.still_prepared) / static_cast<double>(s.taken) : 0.0},
            {"not_taken", {{"a_new_caster", s.not_taken_new.load()}, {"a_changed_caster", s.not_taken_changed.load()}, {"the_view", s.not_taken_other.load()}}},
            {"hidden", {{"left_out_per_view", per_view(s.left_out)}, {"triangles_left_out_per_view", per_view(s.left_out_triangles)}, {"measuring_views", s.measuring.load()}, {"resting_casters_per_view", per_view(s.rested)}, {"woken", s.woken.load()}, {"left_out", s.left_out.load()}, {"now", hidden}}},
            {"checks", std::move(checks)},
            {"us_per_view", {{"scene_thread_publish", s.publish.Mean()}, {"worker_details", s.details.Mean()}, {"worker_scene_and_selection", s.sync.Mean()}, {"worker_plan", s.plan.Mean()},
                             {"cull_by_the_game", s.game_cull_views.load() != 0 ? static_cast<double>(s.game_cull_ns.load()) / 1e3 / static_cast<double>(s.game_cull_views.load()) : 0.0}, {"plan_lists", s.plan_lists.Mean()}, {"plan_describe", s.plan_describe.Mean()}, {"plan_hidden", s.plan_hidden.Mean()}, {"plan_compile", s.plan_compile.Mean()}, {"worker_device", s.device.Mean()}, {"worker_total", s.total.Mean()}, {"resolver_buffers", s.prepare.Mean()}, {"recorder_encode", s.encode.Mean()},
                             {"worker_total_of_the_games_own_path", s.original.Mean()},
                             {"preparation_by_the_game", s.preparation_theirs.Mean()}, {"preparation_when_taken", s.preparation_ours.Mean()}, {"take", s.take.Mean()},
                             {"hand_over_of_the_game", s.hand_over_theirs.Mean()}, {"hand_over_when_taken", s.hand_over_ours.Mean()}}},
            {"totals", {{"publish", s.publish.Total()}, {"worker", s.total.Total()}, {"resolver", s.prepare.Total()}, {"encode", s.encode.Total()}, {"game_worker", s.original.Total()}, {"details", s.details.Total()}, {"sync", s.sync.Total()}, {"plan", s.plan.Total()}, {"plan_lists", s.plan_lists.Total()}, {"plan_describe", s.plan_describe.Total()}, {"plan_hidden", s.plan_hidden.Total()}, {"plan_compile", s.plan_compile.Total()}, {"device", s.device.Total()}, {"preparation_game", s.preparation_theirs.Total()}, {"preparation_taken", s.preparation_ours.Total()}, {"hand_over_game", s.hand_over_theirs.Total()},
                        {"hand_over_taken", s.hand_over_ours.Total()}}}};
}
} // namespace Core::ShadowOwn
