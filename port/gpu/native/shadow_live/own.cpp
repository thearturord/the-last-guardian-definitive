// SPDX-License-Identifier: GPL-2.0-or-later
// own: see own.h. Scene thread: object heads, camera and material values of the frame -> Input. Planner thread, the scene still locked: the casters' details,
// the persistent scene, selection, plan, commands -> Planned. Spot worker: one job. Resolver: the buffers, the still layer's state. Recording thread: the draws.
#include "render_core/cheap.h"
#include "native/render_core/empty_gpu.h"
#include "shadow_live/own.h"
#include "shadow_live/serial.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <nlohmann/json.hpp>
#include "native/native_gpu_costs.h"
#include "native/native_c8.h"
#include "native/native_c8_verify.h"
#include "native/native_c8_view.h"
#include "native/native_coord_trace.h"
#include "native/native_m5_inputs.h"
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
#include "common/thread.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
#include "render_core/takeover.h"
#include "shadow_live/gpu.h"
#include "shadow_live/layer.h"
#include "shadow_live/live.h"
#include "shadow_live/reader.h"
#include "shadow_scene/hidden.h"

#include "native/frame_passes/shadow_extent.h"
namespace Core::ShadowOwn {
using namespace shadow;
using namespace shadow::live;
using namespace Core::ShadowLive;
using json = nlohmann::json;
namespace VStream = Core::Vkb::Stream;
namespace Costs = Core::Vkb::GpuCosts;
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
    u32 task{}; ///< its number in /coord_trace (0: not there)
    std::atomic<u64> ns{0}, n{0};
    void Add(u64 t) {
        ns.fetch_add(t, std::memory_order_relaxed), n.fetch_add(1, std::memory_order_relaxed);
        if (task != 0) Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Task, task, t);
    }
    [[nodiscard]] json Total() const { return {{"ns", ns.load()}, {"n", n.load()}}; } ///< (for windows: two reports subtracted)
    [[nodiscard]] json Mean() const { return n != 0 ? json(static_cast<double>(ns) / static_cast<double>(n) / 1000.0) : json(nullptr); }
};
/// What a plan takes from the pass and the frame does not hold: the last pass's, compared with the real ones when the pass comes
struct PassValues {
    u32 view_type{};
    float second_reference{};
    VkSampler sampler{};
    vk::Format format{};
    [[nodiscard]] bool Same(const PassValues& o) const { return view_type == o.view_type && std::memcmp(&second_reference, &o.second_reference, 4) == 0 && sampler == o.sampler && format == o.format; }
};
/// A finished plan: commands and names. No handle in it but our own pipelines'
struct Planned {
    PassValues with;
    Key atlas{};
    DrawSet rest;                        ///< the pass, or what is left of it over the layer
    std::shared_ptr<const DrawSet> still; ///< the layer's own draws
    u64 layer{};                         ///< its number (0: none)
    u64 measure{};                       ///< with `probes` queries
    u32 probes{};
    std::vector<std::pair<u64, GroupFact>> groups; ///< as planned: their buffers change places until the pass comes
    struct Note { Key instance{}; u64 object{}, material{}; bool compared{}, posed{}; std::array<float, 16> clip_from_object{}; json place; std::optional<std::array<float, 40>> constants; u64 model{}; BufferFact vertices, indices, pieces; u32 section{}; MaterialFact fact{}; };
    std::vector<Note> notes; ///< check mode: what NoteCheck compares
};
// Single producer, one locked SceneDraw traversal. The readers below always
// copy into the input owned by their planner. Neither planner touches these
// heads. In particular, a section vector filled by planner 0 is never copied.
struct HeadBatch {
    bool open{};
    u64 scene{}, list{};
    std::vector<ObjectFact> heads;
};
thread_local HeadBatch batch;
enum class Share { Off, Audit, On };
Share Sharing() {
    const auto& opt = igpu::Get();
    return opt.audit ? Share::Audit : opt.share ? Share::On : Share::Off;
}
/// One frame's light view as the scene thread saw it
struct Input {
    enum class State : u8 { Free, Writing, Published, Taken };
    State state{State::Free};
    bool owned{};     ///< the game has not prepared this view: ours must draw it
    bool completed{}; ///< check mode: owned, and the game's preparation was completed behind our plan
    u64 frame_view{}, serial{};
    u64 label{};      ///< the content clock when it was copied (render_core/content.h)
    std::optional<Mat44> viewer; ///< the main view's matrix (its culling's): who can see the shadows
    ViewFacts facts;
    std::vector<Signature> by_place;
    std::unordered_map<u64, MaterialFact> materials;
    bool pending{}, decided{};     ///< our thread is at it; it will not be refused any more
    std::unique_ptr<Planned> plan;
    std::string why; ///< there is none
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
    std::atomic<u64> shared_views{}, shared_heads{}, audited_heads{}, changed_heads{}, list_misses{};
    std::mutex m; ///< the inputs' states, the material list, the refusals
    std::array<Input, 4> inputs;
    std::array<u64, 4> records{}; ///< the frame's view records this light was published under last (LightOf: whoever has one, its pass is this light's)
    u32 next_record{};
    u64 serial{0};
    std::shared_ptr<const std::vector<u64>> known_materials; ///< of the last plan: their values are copied with the frame
    std::shared_ptr<const Drawable> drawable;                ///< of the last plan
    std::vector<json> checks;                                ///< check mode's notes
    std::vector<json> unwatched;                             ///< the first sections' reads that kept them out of the layer
    std::atomic<bool> forget{false};                         ///< a view was refused half way: what is hidden is not known any more
    std::optional<PassValues> values;                        ///< of the last pass
    u32 streak{0};                                           ///< views drawn since the last one that was not
    std::map<std::string, u64> refused;

    std::condition_variable plan_wanted, plan_done; ///< with `m`
    Input* to_settle{};    ///< the scene thread's view
    Input* to_plan{};
    bool runs{};           ///< the planner thread

    std::mutex worker; ///< everything below: one view at a time
    Mirror mirror;
    u64 frame{0};
    std::unordered_set<u64> last_casters;
    std::vector<std::pair<std::size_t, u64>> caster_places; ///< their places in the object list, and names
    std::unordered_map<u64, Signature> signatures; ///< of the objects read for this view
    std::unordered_map<u64, std::pair<u64, u32>> shader_hash; ///< shader object -> its id and program hash
    Gpu gpu_objects;
    vk::Format format{}; ///< of the slot: they are made for it
    HiddenSections hidden;
    struct { ///< ContentsOf's room, kept
        std::map<Key, u32> places;
        std::vector<Core::Vkb::ContentAsk> asks;
        std::vector<Core::Vkb::ContentFacts> facts;
        std::vector<u32> reads;
    } contents;
    std::atomic<u32> contents_unknown{0}, contents_asked{0};
    Probes probes;
    /// A copy of the slot takes 1.03 ms at 180p's full clock and the layer's draws about 1.35 ns a triangle (cached1: 1.41 M, 1.9 ms): 0.8 M to be even
    StillLayer still{{.worth = igpu::ShadowSize() <= igpu::Small ? 600'000u : 2'400'000u}}; ///< (indices: a quarter of the texels, a quarter of the copy)
    std::shared_ptr<const DrawSet> still_set;
    u64 still_number{};

    struct GroupLook { u64 hash{}; u32 instances{}, looks{}, same{}; int cull{}; bool zero{}; };
    std::map<u64, GroupLook> group_looks; ///< check mode: do the groups' instance records change from view to view? (could they rest in the layer)

    Layer layer; ///< (its own lock)
    TileMarks marks;
    struct { bool holds{}; u64 serial{}; SlotImage slot; u32 turn{}; } tile; ///< (the resolver) the slot is the layer but for the tiles marked in buffer `turn`, as view `serial` left it
    struct Extent { std::array<u64, 4> stamps{}; std::array<float, 4> lo{}, hi{}; bool known{}; };
    std::map<std::array<u64, 6>, Extent> extents; ///< (planner) of the instance groups' meshes, by where their vertices and weights are; made again once those were written
    std::atomic<u64> groups_by_box{0}, groups_by_pixel{0};
    std::vector<std::pair<SlotImage, vk::ImageView>> compared_slots;         ///< (the recording thread, comparing only)
    std::atomic<u64> tiles_restored{0}, tiles_whole{0}, tiles_compared{0};
    PassTimer timer;
    std::once_flag timer_made;
    std::mutex polling;
    std::array<Meter, 7> gpu; ///< by Timed
    std::atomic<u64> joined{0}, kept_out{0};
    std::array<std::atomic<u64>, 5> unwatchable{}; ///< what a section read that is: not there, a texture, in place and no engine buffer, in place, written by the GPU

    Meter preparation_theirs, preparation_ours, hand_over_theirs, hand_over_ours, take{.task = 2};
    Meter planner{.task = 4}, settle{.task = 3}, completion, late_plan{.task = 5};
    std::mutex runs_mutex; ///< (the planner's, and a late plan's)
    render::runs::Cache cut_runs;
    Meter runs_choice;
    std::atomic<u64> runs_frames{0}, runs_triangles{0}, runs_kept{0}, runs_unknown{0}, runs_ranges{0}, runs_meshes{0}, runs_ready{0}, runs_refused{0}, runs_changed{0};
    std::atomic<u64> serial_calls{0}, serial_unobserved{0};
    std::atomic<u64> completed_refused{0}, completed_for_check{0}, checks_missed{0}, replanned{0}, replan_refused{0}, cleared{0}, groups_moved{0}, draws_left_out{0};
    std::atomic<u64> taken{0}, not_taken_new{0}, not_taken_changed{0}, not_taken_other{0}, still_prepared{0}, left_out{0}, rested{0}, woken{0}, edited_instances{0}, edited_meshes{0}, edited_materials{0}, left_out_triangles{0}, measuring{0};
    Meter plan_lists, plan_describe, plan_hidden, plan_contents, plan_compile;
    std::atomic<u64> rebuilt{0}, game_cull_ns{0}, game_cull_views{0};
    u64 late_then{~u64{0}}; ///< (worker) late_materials when the lists were made
    Meter publish{.task = 1}, details, sync, plan, device{.task = 6}, total, prepare{.task = 7}, encode{.task = 8}, original;
    std::atomic<u64> plant_lists{}, plant_direct{};
    /// (/test_delay?rest=4) the map stays as it was drawn between two of the light's 30 updates a second: same place, same light. Used where the pass is submitted, one at a time
    struct { std::mutex m; vk::Image image{}; u32 level{}, slice{}; Mat44 clip{}; double due{}; Clock::time_point before{}; bool promised{}; } kept;
    std::atomic<u64> maps_kept{0}, promises{0}, promises_broken{0};
    struct { std::atomic<u64> views{0}, planes{0}, packets{0}, unseen{0}, indices{0}, unseen_indices{0}, not_asked{0}, seen_permille{0}; } unseen; ///< casters whose shadow the main view cannot see
    std::atomic<u64> published{0}, not_published{0}, views{0}, draws{0}, second_selection{0}, late_materials{0}, lost_buffers{0}, lost_textures{0}, host_buffers{0}, edits{0};
};
/// One state a light, by its place in the scene's chain of light views (not by its atlas slot: a view keeps the slot it was given, whichever that is)
OwnState& S(u32 light = 0) {
    static std::array<OwnState, MostLights>* s = new std::array<OwnState, MostLights>;
    return (*s)[light];
}
std::atomic<u32> g_lights{[] { const char* e = std::getenv("TLG_SHADOW_LIGHTS"); return std::clamp(e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 1u, 1u, MostLights); }()};
/// The place of `view` among the scene's light views; none: not one of ours. Reads the game's memory: call it guarded
std::optional<u32> PlaceOf(u64 scene, u64 view) {
    u64 at = NativeGuest::R<u64>(scene + 0x1bb38);
    for (u32 i = 0; i < g_lights.load(std::memory_order_relaxed) && at != 0; ++i, at = NativeGuest::R<u64>(at)) if (at == view) return i;
    return std::nullopt;
}
std::atomic<bool> g_live{true};
std::atomic<u32> g_parts{[] { const char* e = std::getenv("TLG_SHADOW_PARTS"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : PartPreparation | PartHidden; }()};
std::atomic<u32> g_tiles{[] { const char* e = std::getenv("TLG_LAMP_TILES"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }()};
std::atomic<u32> g_faults{[] { const char* e = std::getenv("TLG_SHADOW_FAULT"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }()};
bool Fault(u32 bit) {
    static std::array<std::atomic<u32>, 4> n{};
    const u32 now = g_faults.load(std::memory_order_relaxed), every = (now & 16) != 0 ? 3 : bit == 8 ? 64 : 16;
    return (now & bit) != 0 && n[static_cast<std::size_t>(std::countr_zero(bit))].fetch_add(1, std::memory_order_relaxed) % every == std::min(7u, every - 1);
}
using render::StreakToTake; ///< views drawn in a row before the game stops preparing them
/// The passes timed on the GPU. Ours with the layer: first what the layer takes, then the rest
enum Timed : u32 { GameSlot0, GameSecondLight, OursWhole, OursCopy, OursCopyRest, OursMake, OursMakeRest };
void PollTimes(OwnState& s) {
    const std::unique_lock lock{s.polling, std::try_to_lock};
    if (!lock) return;
    s.timer.Poll([&](u32 kind, std::span<const u64> ns) { for (std::size_t i = 0; i < ns.size() && kind + i < s.gpu.size(); ++i) s.gpu[kind + i].Add(ns[i]); });
}
void MakeTimer(OwnState& s) { // (the device is there)
    std::call_once(s.timer_made, [&] { // (each light's own: launch two2, one flag for both left the second light without a timer)
        const VkbVulkan::Instance& device = Core::Vkb::Device::Instance();
        s.timer.Make(device.GetDevice(), device.GetAllocator(), device.GetPhysicalDevice().getProperties().limits.timestampPeriod);
    });
}
/// Null: the device is there, and our own objects for this format
const char* MakeDevice(OwnState& s, vk::Format format) {
    if (!Core::Vkb::Device::Ready()) return "no device";
    const VkbVulkan::Instance& device = Core::Vkb::Device::Instance();
    if (const char* why = s.gpu_objects.Make({device.GetDevice(), device.GetAllocator(), device.IsDepthClipEnableSupported(), 0, format})) return why;
    s.probes.Make(device.GetDevice(), device.GetAllocator());
    if (g_tiles.load(std::memory_order_relaxed) != 0 && Gpu::Size() <= TileMarks::Texels * TileMarks::Row) (void)s.marks.Make(device.GetDevice(), device.GetAllocator(), s.gpu_objects.SetLayout(), s.gpu_objects.Layout(), format); // (else the layer is copied whole)
    return nullptr;
}

struct OwnJob final : Core::Vkb::CoordTrace::DrawConsumer {
    void ReadBuffers(VStream::UseSink& sink) const override {
        for (const auto& x : rest.buffers)
            if (x.buffer) sink.Add(VStream::BufferUse(x.buffer,x.offset,x.bytes,false));
    }
    explicit OwnJob(OwnState& of) : s(of) {}
    OwnState& s; ///< the light's
    std::unique_ptr<Planned> plan;
    Bound rest, still;
    ImageBinding slot;
    SlotImage slot_place;
    vk::PipelineLayout layout{};
    vk::Sampler sampler{};
    u64 alignment{1}, serial{}, label{};
    bool prepared{}, control{};
    bool keeps{}; ///< nothing to draw: the slot holds the map of a moment ago
    bool alone{}; ///< nobody else draws into the slot in this frame (no comparison with the game's own pass)
    bool marking{}, restoring{}; ///< (TileMarks) this pass says which tiles it reaches; only the tiles marked before are brought back
    u32 turn{};
    LayerBook::Use use{LayerBook::Use::Draw};
    Layer::Fill fill;
    PassTimer::Ticket time;

    template <u64 light>
    static void Behind(vk::CommandBuffer c, u64 variant, u32 indices) { VStream::CostStamp(c, Costs::Native, Costs::OfLight(Costs::ShadowDraws, light), variant, indices); }
    [[nodiscard]] u64 Part(u64 part) const { return Costs::OfLight(part, &s == &S(0) ? 0 : 1); }
    [[nodiscard]] u8 PassKind() const override { return 0; }
    /// The device's buffers of this moment of the stream (as a draw of the game's resolves its own)
    void Prepare() override {
        const auto t = Clock::now();
        prepared = true;
        if (keeps) {
            resolved = true;
            if (s.tile.serial + 1 == serial) s.tile.serial = serial; // (the slot stays as it is)
            else s.tile.holds = false;
            if (Core::Vkb::CoordTrace::Inputs::Watching(coord_id)) {
                Core::Vkb::CoordTrace::Inputs inputs{coord_id};
                inputs.Finish(1, true);
            }
            return;
        }
        auto found = rest.FindBuffers(plan->rest);
        if (Fault(4) && !rest.buffers.empty()) rest.buffers[rest.buffers.size() / 2] = {}, ++found.missing;
        if (plan->layer != 0) {
            use = control ? LayerBook::Use::Draw : s.layer.Decide(serial, plan->layer, label, *plan->still, fill);
            if (use != LayerBook::Use::Copy) {
                const auto more = still.FindBuffers(*plan->still);
                found.missing += more.missing, found.in_place += more.in_place;
                if (more.missing != 0) s.layer.Forget(); // (what it holds is not the layer)
            }
        }
        { // the slot is still ours from the view before: then only what was drawn over the layer has to go
            const u32 on = g_tiles.load(std::memory_order_relaxed);
            const bool same = s.tile.holds && s.tile.serial + 1 == serial && s.tile.slot.image == slot_place.image && s.tile.slot.mip == slot_place.mip && s.tile.slot.layer == slot_place.layer;
            marking = (on & 1) != 0 && alone && !control && plan->layer != 0 && use != LayerBook::Use::Draw && !plan->rest.marking.empty() && s.marks.Made() && s.layer.image.View();
            restoring = marking && same && use == LayerBook::Use::Copy;
            turn = s.tile.turn + 1;
            s.tile = {marking, serial, slot_place, turn};
            if (use == LayerBook::Use::Copy && plan->layer != 0) (restoring ? s.tiles_restored : s.tiles_whole).fetch_add(1, std::memory_order_relaxed);
        }
        s.lost_buffers.fetch_add(found.missing, std::memory_order_relaxed), s.host_buffers.fetch_add(found.in_place, std::memory_order_relaxed);
        resolved = !found.missing && !plan->layer && !control;
        if (Core::Vkb::CoordTrace::Inputs::Watching(coord_id)) {
            Core::Vkb::CoordTrace::Inputs inputs{coord_id};
            inputs.Add(VStream::ImageUse(slot.image, true));
            for (std::size_t n=0;n<rest.buffers.size();++n) {
                const auto& x=rest.buffers[n];
                if (!x.buffer) continue;
                const auto u=VStream::BufferUse(x.buffer,x.offset,x.bytes,false);
                inputs.Add(u);
                if (Core::Vkb::CoordTrace::Boundaries() && render::publication::Candidate(x.bytes)) {
                    const auto& b=plan->rest.buffers[n];
                    Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::DrawSource,coord_id,
                                              u.handle,b.at.address,b.packedOwner);
                }
            }
            for (const auto& x : rest.textures)
                if (x.image) inputs.Add(VStream::ImageUse(x.image, false));
            inputs.Finish(1, !found.missing && !plan->layer && !control);
        }
        s.prepare.Add(Since(t));
    }
    /// (measuring) every texel of the slot, before anything is drawn over it, against the layer
    void CompareWithLayer(vk::CommandBuffer cmd) {
        auto& known = s.compared_slots;
        auto it = std::find_if(known.begin(), known.end(), [&](const auto& x) { return x.first.image == slot_place.image && x.first.mip == slot_place.mip && x.first.layer == slot_place.layer; });
        if (it == known.end()) {
            const auto [r, view] = Core::Vkb::Device::Instance().GetDevice().createImageView({.image = slot_place.image, .viewType = vk::ImageViewType::e2D, .format = s.format,
                                                                                              .subresourceRange = {vk::ImageAspectFlagBits::eDepth, slot_place.mip, 1, slot_place.layer, 1}});
            if (r != vk::Result::eSuccess) return;
            it = known.insert(known.end(), {slot_place, view});
        }
        const BufferBinding found = s.marks.Found();
        (void)VStream::Hazard(cmd, {VStream::ImageUse(slot.image, false), VStream::ImageUse(s.layer.image.Image(), false), VStream::BufferUse(found.buffer, found.offset, found.bytes, true)}, VStream::Agent::Graphics);
        s.marks.Compare(cmd, layout, it->second, s.layer.image.View(), sampler);
        s.tiles_compared.fetch_add(1, std::memory_order_relaxed);
    }
    void Run(vk::CommandBuffer cmd) override {
        if (!prepared) Prepare();
        if (keeps) {
            VStream::RecordedNothing(); // (else it counts as work nobody described, and the physics queries wait for it)
            return;
        }
        const auto t = Clock::now();
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Native, Core::Vkb::CoordTrace::Current(), 1);
        const auto tiles_use = [&](u32 which, bool write) { const BufferBinding b = s.marks.Of(which); return VStream::BufferUse(b.buffer, b.offset, b.bytes, write); };
        const auto depends = [&](std::initializer_list<std::pair<const DrawSet*, const Bound*>> sets, bool marks) {
            std::vector<VStream::Use> uses{VStream::ImageUse(slot.image, true)};
            if (marks) uses.push_back(tiles_use(turn, true));
            for (const auto& [set, b] : sets) {
                for (const BufferBinding& x : b->buffers) if (x.buffer) uses.push_back(VStream::BufferUse(x.buffer, x.offset, x.bytes, false));
                for (const ImageBinding& x : b->textures) if (x.image) uses.push_back(VStream::ImageUse(x.image, false));
            }
            (void)VStream::Hazard(cmd, uses, VStream::Agent::Graphics);
        };
        const auto moves = [&](bool from_slot) {
            (void)VStream::Hazard(cmd, {VStream::ImageUse(slot.image, !from_slot), VStream::ImageUse(s.layer.image.Image(), from_slot)}, VStream::Agent::Transfer);
        };
        const auto draw = [&](const DrawSet& set, const Bound& b, bool marks = false) {
            depends({{&set, &b}}, marks);
            auto names = BindingsOf(set, b, plan->atlas, slot, sampler, layout, alignment, s.probes.pool);
            if (marks) {
                std::vector<GroupReach> reach;
                reach.reserve(set.groups.size());
                for (const DrawSet::Group& g : set.groups) {
                    GroupReach r = g.reach;
                    const auto records = names.buffer(g.records), list = g.list.valid() ? names.buffer(g.list) : std::nullopt, args = g.args.valid() ? names.buffer(g.args) : std::nullopt;
                    if (!records || (g.list.valid() && !list) || (g.args.valid() && !args)) continue; // (its draw is left out as well)
                    r.records = *records;
                    if (list) r.list = *list;
                    if (args) r.args = {args->buffer, args->offset + g.args_offset, args->bytes};
                    reach.push_back(r);
                }
                s.marks.Reach(cmd, layout, turn, reach, alignment);
                s.marks.Bind(cmd, layout, turn);
                names.pipeline = [&set](const PipelineKey& k) {
                    const auto it = std::find_if(set.marking.begin(), set.marking.end(), [&](const auto& p) { return p.first == k; });
                    return it != set.marking.end() ? it->second : vk::Pipeline{};
                };
            }
            if (set.visible.Draws() != 0) names.visible = &set.visible;
            if (VStream::Costing() > 1) names.behind_draw = &s == &S(0) ? &Behind<0> : &Behind<1>;
            s.draws_left_out.fetch_add(Encode(cmd, set.commands, names), std::memory_order_relaxed);
        };
        VStream::BreakPass(cmd);
        VStream::CostStamp(cmd, Costs::Native, Part(Costs::PartBefore));
        s.timer.Start(cmd, time);
        if (marking) (void)VStream::Hazard(cmd, {tiles_use(turn, true)}, VStream::Agent::Transfer), s.marks.Clear(cmd, turn);
        if (plan->layer != 0) {
            if (use == LayerBook::Use::Copy) {
                const u32 on = g_tiles.load(std::memory_order_relaxed);
                if (restoring) {
                    (void)VStream::Hazard(cmd, {VStream::ImageUse(slot.image, true), VStream::ImageUse(s.layer.image.Image(), false), tiles_use(turn - 1, false)}, VStream::Agent::Graphics);
                    s.marks.Restore(cmd, layout, slot, s.layer.image.View(), sampler, turn - 1, (on & 4) != 0);
                } else {
                    moves(false), s.layer.image.Give(cmd, slot_place);
                }
                if ((on & 2) != 0 && marking) CompareWithLayer(cmd);
            } else {
                draw(*plan->still, still);
                if (use == LayerBook::Use::Make) moves(true), s.layer.image.Take(cmd, slot_place), Layer::Watch(std::move(fill));
            }
            s.timer.Mark(cmd, time, 1);
            VStream::CostStamp(cmd, Costs::Native, Part(use == LayerBook::Use::Copy ? Costs::ShadowCopy : Costs::ShadowStill));
        }
        if (plan->measure != 0) cmd.resetQueryPool(s.probes.pool, 0, plan->probes);
        draw(plan->rest, rest, marking);
        if (plan->measure != 0) s.probes.Answer(cmd, plan->probes, plan->measure);
        VStream::CostStamp(cmd, Costs::Native, Part(Costs::ShadowDraws));
        const u32 marks = plan->layer != 0 ? 3 : 2;
        s.timer.Say(time, plan->layer == 0 ? OursWhole : use == LayerBook::Use::Copy ? OursCopy : OursMake);
        s.timer.Mark(cmd, time, marks - 1), s.timer.Finish(cmd, time, marks);
        VStream::CostStamp(cmd, Costs::Native, Part(Costs::ShadowTimer));
        Core::Vkb::Graphics::ForgetDrawState(); // (the next draw of this recording sends its pipeline, state and set again)
        s.encode.Add(Since(t));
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
    if (Sharing() != Share::Off) in.by_place[index] = ReadSignature(o.id);
    else s.signatures[o.id] = ReadSignature(o.id);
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

/// Check mode, the planner: what our pass was made of, for NoteCheck
void KeepNotes(Planned& to, const ViewFacts& v, const shadow::live::Scene& scene, const Pass& drawing) {
    const auto place = [&](const ObjectFact& o) { // its box in the slot's texels
        std::array<float, 4> at{1e9f, 1e9f, -1e9f, -1e9f};
        for (u32 c = 0; c < 8; ++c) {
            const Vec3 p{o.box[(c & 1) != 0 ? 4 : 0], o.box[(c & 2) != 0 ? 5 : 1], o.box[(c & 4) != 0 ? 6 : 2]};
            const auto clip = [&](std::size_t k) { return p[0] * v.clip_from_world[k] + p[1] * v.clip_from_world[4 + k] + p[2] * v.clip_from_world[8 + k] + v.clip_from_world[12 + k]; };
            const float x = (clip(0) / clip(3) * 0.5f + 0.5f) * float(Gpu::Size()), y = (0.5f - clip(1) / clip(3) * 0.5f) * float(Gpu::Size());
            at = {std::min(at[0], x), std::min(at[1], y), std::max(at[2], x), std::max(at[3], y)};
        }
        return json{static_cast<int>(at[0]), static_cast<int>(at[1]), static_cast<int>(at[2]), static_cast<int>(at[3])};
    };
    for (const Packet& p : drawing.packets) {
        const ObjectFact& o = v.objects[scene.ObjectOf(p.instance)];
        Planned::Note n{.instance = p.instance, .object = o.id, .material = p.alpha_texture.valid() ? scene.materials.at(p.material) : 0, .compared = o.group == 0, .posed = p.posed, .clip_from_object = p.clip_from_object, .place = place(o)};
        n.section = p.section;
        if (const auto m = v.materials.find(n.material); m != v.materials.end()) {
            n.constants = m->second.constants;
            n.fact = m->second;
        }
        if (o.group == 0) n.model = o.model, n.vertices = scene.buffers.at(p.vertex_buffer), n.indices = scene.buffers.at(p.index_buffer), n.pieces = p.packed_matrices.valid() ? scene.buffers.at(p.packed_matrices) : BufferFact{};
        to.notes.push_back(std::move(n));
    }
}
// Only on a diagnostic copy. Use the buffer object actually bound by this
// worker for this primitive. Re-reading a material's current index would miss
// switches halfway through the pass. Restore even a coalesced alpha binding.
static bool ProbeVersions(std::vector<Command>& commands, const Planned& plan, const PassIn& pass, u32 light) {
    std::vector<Command> out;
    std::optional<cmd::Alpha> published;
    unsigned changes=0, ambiguous=0, examined=0;
    for (const auto& c : commands) {
        if (const auto* a=std::get_if<cmd::Alpha>(&c)) published=*a;
        const auto* d=std::get_if<cmd::Draw>(&c);
        if (!d || !published) { out.push_back(c); continue; }
        const auto n=std::find_if(plan.notes.begin(),plan.notes.end(),[&](const auto& note){
            return note.instance==d->instance && note.section==d->section;
        });
        if (n==plan.notes.end() || !n->constants) { out.push_back(c); continue; }
        u64 buffer=0;
        for (const auto& b:*pass.versions) {
            if (n->object!=b.object || n->material!=b.material || d->first!=b.first || d->count!=b.count) continue;
            if (buffer && buffer!=b.buffer) { buffer=0; ++ambiguous; break; }
            buffer=b.buffer;
        }
        if (!buffer) { out.push_back(c); continue; }
        auto fact=n->fact;
        bool valid=false;
        if (!Guarded([&]{
            using NativeGuest::R;
            const auto v=DecodeBuffer(R<std::array<u32,4>>(buffer+0x60));
            if (!v.address || v.bytes<sizeof(*fact.constants)) return;
            fact.constants=R<std::array<float,40>>(v.address);
            valid=v==DecodeBuffer(R<std::array<u32,4>>(buffer+0x60));
        }) || !valid) return false;
        ++examined;
        const auto a=BoundAlpha(fact,published->test);
        if (a==published->test) { out.push_back(c); continue; }
        if (!std::isfinite(a.reference) || !std::all_of(a.uv_transform.begin(),a.uv_transform.end(),
            [](float f){ return std::isfinite(f); })) return false;
        out.emplace_back(cmd::Alpha{published->texture,a});
        out.push_back(c);
        out.emplace_back(*published);
        ++changes;
        std::fprintf(stderr,"version-draw seq=%llu object=%llx material=%llx section=%u from=%llx to=%llx light=%u\n",
            (unsigned long long)pass.check,(unsigned long long)n->object,(unsigned long long)n->material,
            d->section,(unsigned long long)n->fact.constants_from,(unsigned long long)buffer,light);
    }
    std::fprintf(stderr,"version-test seq=%llu examined=%u changed=%u ambiguous=%u light=%u\n",
        (unsigned long long)pass.check,examined,changes,ambiguous,light);
    if (!changes || ambiguous) return false;
    commands.swap(out);
    return true;
}

/// The spot worker: where the game's own inputs, read now that its pass has run, are not the planned ones
void NoteCheck(OwnState& s, const Input& in, const PassIn& pass, const Planned& plan) {
    std::unordered_map<u64, std::array<float, 16>> theirs;
    std::unordered_map<u64, bool> moved;
    json pieces = json::array(); // (meshes made of pieces: their matrices are written in place every frame, which no address shows. The last write against the view's own label)
    json meshes = json::array(); // (a pose or a mesh the game's pass draws from another buffer than the plan names)
    const bool read = Guarded([&] {
        using NativeGuest::R;
        const u64 list = R<u64>(pass.frame_view + 0x478);
        for (u32 i = 0, n = std::min(R<u32>(pass.frame_view + 0x480), 16384u); i < n; ++i) {
            const u64 batch = R<u64>(list + 8ull * i);
            theirs[R<u64>(batch + 0x70)] = ReadBatchMatrix(batch);
        }
        for (const auto& n : plan.notes) {
            MaterialFact now;
            if (n.constants && !moved.contains(n.material) && ReadMaterial(n.material, now) && now.constants) moved[n.material] = std::memcmp(&*now.constants, &*n.constants, sizeof *n.constants) != 0;
        }
        std::unordered_set<u64> looked;
        for (const auto& n : plan.notes) {
            if (n.model == 0 || !looked.insert(n.object).second) continue;
            const u64 model = ReadObject(n.object).model;
            const ModelFact is = ReadModel(model);
            if (n.pieces.address != 0) {
                const Core::Vkb::ContentAsk ask{.address = n.pieces.address, .size = n.pieces.bytes};
                Core::Vkb::ContentFacts f;
                Core::Vkb::PeekContents({&ask, 1}, {&f, 1});
                pieces.push_back({{"object", n.object}, {"place", n.place}, {"elsewhere", is.At(Stream::PackedMatrices).address != n.pieces.address}, {"written", f.stamp}, {"after_the_view_was_published", f.stamp > in.label}, {"on_device", f.handle != 0}, {"watchable", f.watchable}});
            }
            if (model == n.model && is.vertices.address == n.vertices.address && is.vertices.bytes == n.vertices.bytes && is.indices.address == n.indices.address && is.indices.bytes == n.indices.bytes) continue;
            meshes.push_back({{"place", n.place}, {"posed", n.posed}, {"another_model", model != n.model}, {"vertices", {n.vertices.address, n.vertices.bytes, is.vertices.address, is.vertices.bytes}}, {"indices", {n.indices.address, n.indices.bytes, is.indices.address, is.indices.bytes}}});
        }
    });
    json matrices = json::array(), materials = json::array();
    std::unordered_set<u64> seen, missing; // (planned, but not in the game's list: nothing else would say so)
    json not_in_the_games_list = json::array();
    u32 compared = 0;
    for (const auto& p : plan.notes) {
        if (const auto it = moved.find(p.material); it != moved.end() && it->second) materials.push_back(p.place);
        const auto it = theirs.find(p.object);
        if (p.compared && it == theirs.end() && missing.insert(p.object).second && not_in_the_games_list.size() < 64) not_in_the_games_list.push_back({{"object", p.object}, {"place", p.place}});
        if (!p.compared || it == theirs.end() || !seen.insert(p.object).second) continue;
        ++compared;
        float gap = 0;
        for (std::size_t r = 0; r < 4; ++r) for (std::size_t c = 0; c < 4; ++c) gap = std::max(gap, std::fabs(p.clip_from_object[4 * r + c] - it->second[4 * c + r]));
        if (gap != 0) matrices.push_back({{"place", p.place}, {"gap", gap}, {"posed", p.posed}});
    }
    const std::scoped_lock lock{s.m};
    s.checks.push_back({{"seq", pass.check}, {"read", read}, {"control", pass.leave_one_out}, {"objects_compared", compared}, {"planned_without_the_games_preparation", in.owned}, {"layer", plan.layer}, {"pieces", std::move(pieces)}, {"published", in.label}, {"not_in_the_games_list", std::move(not_in_the_games_list)}, {"moved_in_the_games_constants", std::move(matrices)}, {"materials_moved", std::move(materials)}, {"meshes_elsewhere", std::move(meshes)}});
    if (s.checks.size() > 96) s.checks.erase(s.checks.begin());
}

/// The box of an instance group's mesh (every vertex of its buffer: whichever the draw's arguments pick) and the range of its blend weights. Null: not known, or it cannot be told when it changes
const OwnState::Extent* ExtentOf(OwnState& s, const Packet& p, const shadow::live::Scene& scene) {
    const auto at = [&](const Key& k) { const auto b = k.valid() ? scene.buffers.find(k) : scene.buffers.end(); return b != scene.buffers.end() ? b->second : BufferFact{}; };
    const BufferFact vertices = at(p.vertex_buffer), weights = at(p.blend_weights);
    const bool blend = p.variant == DepthVariant::GroupBlendCutout;
    constexpr u64 Most = 4u << 20;
    if (vertices.address == 0 || vertices.bytes > Most || weights.bytes > Most || p.position != PositionFormat::Float3 || p.vertex_stride < 12 || (blend && weights.address == 0)) return nullptr;
    const std::array<Core::Vkb::ContentAsk, 2> asks{{{.address = vertices.address, .size = vertices.bytes}, {.address = weights.address, .size = weights.bytes}}};
    std::array<Core::Vkb::ContentFacts, 2> now{};
    const std::size_t n = blend ? 2 : 1;
    Core::Vkb::PeekContents(std::span{asks}.first(n), std::span{now}.first(n));
    for (std::size_t i = 0; i < n; ++i) if (!now[i].there || !now[i].watchable) return nullptr;
    if (s.extents.size() > 512) s.extents.clear();
    OwnState::Extent& e = s.extents[{vertices.address, vertices.bytes, p.vertex_stride, p.position_offset, blend ? weights.address : 0, blend ? weights.bytes : 0}];
    const std::array<u64, 4> stamps{now[0].id, now[0].stamp + 1, now[1].id, now[1].stamp + 1};
    if (e.stamps == stamps) return e.known ? &e : nullptr;
    e = {.stamps = stamps, .lo = {1e30f, 1e30f, 1e30f, 0.f}, .hi = {-1e30f, -1e30f, -1e30f, 1.f}};
    e.known = Guarded([&] {
        for (u64 v = 0; (v + 1) * p.vertex_stride <= vertices.bytes; ++v) {
            const auto xyz = NativeGuest::R<std::array<float, 3>>(vertices.address + v * p.vertex_stride + p.position_offset);
            for (std::size_t i = 0; i < 3; ++i) e.lo[i] = std::min(e.lo[i], xyz[i]), e.hi[i] = std::max(e.hi[i], xyz[i]);
        }
        for (u64 v = 0; blend && (v + 1) * 16 <= weights.bytes; ++v) {
            const float k = NativeGuest::R<float>(weights.address + v * 16);
            e.lo[3] = std::min(e.lo[3], k), e.hi[3] = std::max(e.hi[3], k);
        }
    });
    for (std::size_t i = 0; i < 4; ++i) e.known = e.known && std::isfinite(e.lo[i]) && std::isfinite(e.hi[i]) && e.lo[i] <= e.hi[i] && std::fabs(e.lo[i]) < 1e6f && std::fabs(e.hi[i]) < 1e6f;
    return e.known ? &e : nullptr;
}
/// A described pass -> finished commands and the names they use, all of them there now. Empty: done
std::string MakeSet(OwnState& s, Pass&& pass, const shadow::live::Scene& scene, DrawSet& out, bool marks = false) {
    if (pass.packets.empty() && !pass.keep) return "an empty pass";
    if ((Core::TestDelay::TriangleRuns() & 2) != 0) { // (only the light's triangles: render_core/triangle_runs.h; in the order of the packets, which the unit keeps)
        const auto cut = Clock::now();
        const std::scoped_lock lock{s.runs_mutex};
        s.cut_runs.Step([](u64 address, void* to, std::size_t bytes) { return Guarded([&] { std::memcpy(to, reinterpret_cast<const void*>(address), bytes); }); });
        const auto at = [&](const Key& k) -> render::runs::Bytes {
            const auto b = k.valid() ? scene.buffers.find(k) : scene.buffers.end();
            return b != scene.buffers.end() ? render::runs::Bytes{b->second.address, b->second.bytes} : render::runs::Bytes{};
        };
        for (const Packet& p : pass.packets) {
            const bool still = p.source == DrawSource::Single && !p.posed && p.topology == Topology::TriangleList && p.vertex_stride == 32 && p.position_offset == 0 && p.position == PositionFormat::Float3 && p.index_bytes == 2;
            render::runs::Mesh mesh;
            std::array<float, 16> clip{};
            if (still) {
                mesh = {.indices = at(p.index_buffer), .vertices = at(p.vertex_buffer), .ids = at(p.packed_ids), .rows = at(p.packed_matrices), .first = p.first_index, .count = p.index_count, .base = static_cast<u32>(p.base_vertex)};
                for (u32 r = 0; r < 4; ++r) for (u32 c = 0; c < 4; ++c) clip[c * 4 + r] = p.clip_from_object[r * 4 + c];
            }
            const bool known = still && p.base_vertex >= 0 && mesh.indices.address != 0 && mesh.vertices.address != 0 && p.packed_ids.valid() == (mesh.ids.address != 0) && p.packed_matrices.valid() == (mesh.rows.address != 0);
            s.cut_runs.Add(out.visible, known ? &mesh : nullptr, p.first_index, p.index_count, clip);
        }
        const auto n = s.cut_runs.Count();
        ++s.runs_frames, s.runs_triangles += out.visible.triangles, s.runs_kept += out.visible.kept, s.runs_unknown += out.visible.unknown, s.runs_ranges += out.visible.ranges.size();
        s.runs_meshes = n.meshes, s.runs_ready = n.ready, s.runs_refused = n.refused, s.runs_changed = n.changed, s.runs_choice.Add(Since(cut));
    }
    auto compiled = Compile(std::move(pass), scene.table, {.packets_per_span = 4096});
    if (!ok(compiled)) return "unit refused: " + Text(std::get<Refusal>(compiled));
    const Schedule schedule = std::get<Schedule>(std::move(compiled));
    Unit unit{schedule};
    for (u32 i = 0; i < schedule->spans.size(); ++i) {
        auto chunk = RecordSpan(schedule, i);
        if (!ok(chunk)) return "unit refused: " + Text(std::get<Refusal>(chunk));
        if (const auto bad = unit.Deliver(std::get<Chunk>(std::move(chunk)))) return "unit refused: " + Text(*bad);
    }
    CollectSink sink{out.commands};
    if (const auto bad = unit.Commit(sink, shadow::Live{1, scene.atlas})) return "unit refused: " + Text(*bad);
    const u64 alignment = Core::Vkb::Device::Instance().StorageMinAlignment();
    for (const Use& u : schedule->uses) { // (sorted by resource)
        if (u.stage == Stage::DepthTarget) continue;
        if (u.stage == Stage::Pixel) {
            if (out.textures.empty() || !(out.textures.back().key == u.resource)) out.textures.push_back({u.resource, scene.textures.at(u.resource)});
            continue;
        }
        if (out.buffers.empty() || !(out.buffers.back().key == u.resource)) out.buffers.push_back({u.resource, scene.buffers.at(u.resource)});
        u64& align = out.buffers.back().align;
        align = std::max(align, u.stage == Stage::Vertex ? alignment : u.stage == Stage::Index ? u64{2} : u64{4});
    }
    for (const auto& b : out.buffers) out.places.Put(b.key, static_cast<std::size_t>(&b - out.buffers.data()));
    for (const auto& x : out.textures) out.places.Put(x.key, out.buffers.size() + static_cast<std::size_t>(&x - out.textures.data())); // (what is gone when the job comes to it: its draws are left out)
    std::vector<PipelineKey> by_pixel; // (tile marks) some draw with this pipeline has to say itself where it draws
    for (const Packet& p : schedule->pass.packets) {
        if (p.packed_matrices.valid() && Core::Vkb::CoordTrace::Boundaries())
            for (auto& b:out.buffers) if (b.key==p.packed_matrices)
                b.packedOwner=b.packedOwner && b.packedOwner!=p.instance.index+1 ? ~0u : p.instance.index+1;
        if (p.vertex_stride % 4 != 0 || p.position_offset % 4 != 0 || (p.uv_offset != ~0u && p.uv_offset % 4 != 0)) return "a vertex layout that is not whole words";
        if (p.probe != 0 && !s.probes.pool) return "no queries for the probes";
        const PipelineKey key = KeyOf(PipelineOf(schedule->pass, p));
        if (std::none_of(out.pipelines.begin(), out.pipelines.end(), [&](const auto& x) { return x.first == key; })) {
            s.gpu_objects.MakePipeline(key);
            const vk::Pipeline made = s.gpu_objects.Find(key);
            if (!made) return "a pipeline is not made";
            out.pipelines.emplace_back(key, made);
        }
        if (marks && p.probe == 0) {
            const OwnState::Extent* e = p.source != DrawSource::Single ? ExtentOf(s, p, scene) : nullptr;
            if (e != nullptr) {
                DrawSet::Group g{.records = p.records, .list = p.list, .args = p.source == DrawSource::ProducerList ? p.args : Key{}, .args_offset = p.args_offset};
                for (std::size_t i = 0; i < 3; ++i) g.reach.centre[i] = (e->lo[i] + e->hi[i]) * .5f, g.reach.extent[i] = (e->hi[i] - e->lo[i]) * .5f * 1.0001f;
                g.reach.centre[3] = e->lo[3], g.reach.extent[3] = e->hi[3];
                g.reach.clip_from_world = p.clip_from_object, g.reach.most = p.instances, g.reach.blend = p.variant == DepthVariant::GroupBlendCutout;
                out.groups.push_back(g);
            } else if (std::none_of(by_pixel.begin(), by_pixel.end(), [&](const auto& k) { return k == key; })) {
                by_pixel.push_back(key);
            }
            if (p.source != DrawSource::Single) (e != nullptr ? s.groups_by_box : s.groups_by_pixel).fetch_add(1, std::memory_order_relaxed);
        }
        if (p.probe == 0 && p.variant == DepthVariant::GroupBlendCutout) {
            if (p.source == DrawSource::ProducerList) ++out.plant_lists;
            else ++out.plant_direct;
        }
        if (p.probe == 0) ++out.draws, out.triangles += p.index_count / 3 * (p.source == DrawSource::AllInstances ? p.instances : 1);
    }
    for (const auto& [key, made] : out.pipelines) {
        if (!marks) break;
        vk::Pipeline marking = made;
        if (std::any_of(by_pixel.begin(), by_pixel.end(), [&](const auto& k) { return k == key; })) s.gpu_objects.MakePipeline(key, true), marking = s.gpu_objects.Find(key, true);
        if (marking) out.marking.emplace_back(key, marking);
        else marks = false, out.marking.clear(); // (then the layer is copied whole)
    }
    return {};
}
/// What a packet reads, as a watcher asks for it
std::vector<Key> ReadsOf(const Packet& p) {
    std::vector<Key> k;
    for (const Key& x : {p.vertex_buffer, p.index_buffer, p.uv1_buffer, p.packed_ids, p.packed_matrices, p.cell_ids, p.cell_table, p.blend_weights, p.records, p.list, p.args, p.alpha_texture}) if (x.valid()) k.push_back(x);
    return k;
}

/// One number per packet for everything it reads: another one once any of it was written, 0 when that cannot be told (a write that is on its way, memory read in place).
/// `label`: the content clock when the view was published
void ContentsOf(OwnState& s, const shadow::live::Scene& scene, u64 label, std::span<const Packet* const> packets, std::span<u64> out) {
    const auto t = Clock::now();
    auto& c = s.contents;
    c.places.clear(), c.asks.clear(), c.reads.clear();
    for (const Packet* p : packets) {
        for (const Key& k : {p->vertex_buffer, p->index_buffer, p->uv1_buffer, p->packed_ids, p->packed_matrices, p->cell_ids, p->cell_table, p->blend_weights, p->records, p->list, p->args, p->alpha_texture}) {
            if (!k.valid()) continue;
            const auto [it, fresh] = c.places.try_emplace(k, static_cast<u32>(c.asks.size()));
            if (fresh) {
                if (const auto x = scene.textures.find(k); x != scene.textures.end()) c.asks.push_back({.view = x->second});
                else if (const auto y = scene.buffers.find(k); y != scene.buffers.end()) c.asks.push_back({.address = y->second.address, .size = y->second.bytes});
                else c.asks.push_back({}); // (nothing is there under no name: 0)
            }
            c.reads.push_back(it->second);
        }
        c.reads.push_back(~0u);
    }
    c.facts.assign(c.asks.size(), {});
    for (std::size_t i = 0; i < c.asks.size(); i += 64) { // (in parts: the lock is the one every lookup takes)
        const std::size_t n = std::min<std::size_t>(64, c.asks.size() - i);
        Core::Vkb::PeekContents({&c.asks[i], n}, {&c.facts[i], n});
    }
    std::size_t at = 0;
    u32 unknown = 0;
    for (u64& x : out) {
        bool known = true;
        x = 0x9e3779b97f4a7c15ull;
        for (; c.reads[at] != ~0u; ++at) {
            const Core::Vkb::ContentFacts& f = c.facts[c.reads[at]];
            known = known && f.there && f.watchable && f.stamp <= label;
            for (const u64 v : {f.id, f.handle, f.offset, f.stamp}) x = (x ^ v) * 0x100000001b3ull + (x >> 29);
        }
        ++at, x = known ? x | 1 : 0, unknown += !known;
    }
    s.contents_unknown.store(unknown, std::memory_order_relaxed), s.contents_asked.store(static_cast<u32>(c.asks.size()), std::memory_order_relaxed), s.plan_contents.Add(Since(t));
}
struct ReadsFound { bool there{true}, watchable{true}; u64 content{}; };
ReadsFound Reads(OwnState& s, const shadow::live::Scene& scene, const Packet& p, bool joins = false) {
    std::array<Core::Vkb::ContentAsk, 12> asks{};
    std::array<Core::Vkb::ContentFacts, 12> are{};
    std::size_t n = 0;
    for (const Key& k : ReadsOf(p)) {
        if (const auto x = scene.textures.find(k); x != scene.textures.end()) asks[n++] = {.view = x->second};
        else if (const auto y = scene.buffers.find(k); y != scene.buffers.end()) asks[n++] = {.address = y->second.address, .size = y->second.bytes};
        else return {false, false};
    }
    Core::Vkb::PeekContents({asks.data(), n}, {are.data(), n});
    ReadsFound f;
    for (std::size_t i = 0; i < n; ++i) {
        f.there = f.there && are[i].there, f.watchable = f.watchable && are[i].watchable;
        for (const u64 x : {are[i].id, are[i].handle, are[i].offset, are[i].stamp}) f.content = (f.content ^ x) * 0x100000001b3ull + (f.content >> 29);
        if (joins && !are[i].watchable) {
            const std::scoped_lock lock{s.m};
            if (s.unwatched.size() < 24) s.unwatched.push_back({{"section", p.section}, {"variant", static_cast<u32>(p.variant)}, {"read", i}, {"texture", asks[i].view != 0}, {"bytes", asks[i].size}, {"address", asks[i].address}, {"object", are[i].id}, {"device", are[i].handle != 0}, {"indices", p.index_count}, {"posed", p.posed}});
        }
        if (joins && (!are[i].there || !are[i].watchable)) s.unwatchable[!are[i].there ? 0 : asks[i].view != 0 ? 1 : are[i].handle == 0 ? are[i].id == 0 ? 2 : 3 : 4].fetch_add(1, std::memory_order_relaxed);
    }
    return f;
}
/// /test_delay?rest=8 (test, off; 16: counted only): a caster drawn over the kept layer is left out when no point the main view sees can lie in its shadow. The view is opened by
/// a quarter (a kept map serves the next frame's camera too, the fog reads a froxel beside it), a box grows by the reach of the filter. Not asked: what the culling does not ask either
void LeaveUnseen(OwnState& s, const Input& in, const shadow::live::Scene& scene, Pass& drawing, bool leave) {
    constexpr float Widen = 1.25f, Reach = 0.03f, Least = 0.25f;
    const ViewFacts& v = in.facts;
    const auto hull = render::cull::CasterHull(*in.viewer, v.eye, Widen);
    auto& n = s.unseen;
    n.views.fetch_add(1, std::memory_order_relaxed), n.planes.fetch_add(hull.size(), std::memory_order_relaxed);
    n.seen_permille.fetch_add(static_cast<u64>(1000 * render::cull::SeenPart(*in.viewer, v.clip_from_world, v.eye, Widen)), std::memory_order_relaxed);
    if (hull.empty()) return;
    std::size_t left = drawing.packets.size();
    std::erase_if(drawing.packets, [&](const Packet& p) {
        const ObjectFact& o = v.objects[scene.ObjectOf(p.instance)];
        n.packets.fetch_add(1, std::memory_order_relaxed), n.indices.fetch_add(p.index_count, std::memory_order_relaxed);
        if (o.group != 0 || o.component_bypass || o.skin_force || p.source != DrawSource::Single || p.probe != 0 || (o.state_high == 1 && !o.skin_ready)) {
            n.not_asked.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        render::Box b{{o.box[0], o.box[1], o.box[2]}, {o.box[4], o.box[5], o.box[6]}};
        const float grow = Reach * std::sqrt(render::cull::CentreDistanceSquared(b, v.eye)) + Least;
        for (std::size_t i = 0; i < 3; ++i) b.lo[i] -= grow, b.hi[i] += grow;
        if (!std::any_of(hull.begin(), hull.end(), [&](const render::Plane& q) { return render::cull::OutsidePlane(q, b); })) return false;
        n.unseen.fetch_add(1, std::memory_order_relaxed), n.unseen_indices.fetch_add(p.index_count, std::memory_order_relaxed);
        return leave && --left != 0; // (a pass is never empty)
    });
}
/// `again`: the pass came with other values than the plan's. The whole view once more, from the frame's own facts, with nothing left out; what is kept from
/// frame to frame stays as the last plan left it
/// `decided`: called once nothing of the game's is read any more and no fact can refuse the view: the scene may go on while the commands are made
std::string PlanView(OwnState& s, Input& in, const PassValues& with, Planned& out, bool again, const std::function<void()>& decided) {
    ViewFacts& v = in.facts;
    if (s.format != vk::Format{} && s.format != with.format) return "the slot's format changed";
    s.format = with.format;
    if (const char* why = MakeDevice(s, with.format)) return why;
    if (!again) v.models.clear(), v.materials.clear(), v.groups.clear(), s.signatures.clear(), s.probes.Poll(s.hidden), PollTimes(s);
    if (again && !Guarded([&] { for (auto& [id, g] : v.groups) g = ReadGroup(id, with.view_type); })) return "a read faulted";
    const bool indexed = Sharing() != Share::Off;
    if (indexed && !again) in.by_place.resize(v.objects.size());
    const auto signature = [&](std::size_t i, u64 id) -> const Signature& {
        return indexed ? in.by_place[i] : s.signatures[id];
    };
    const u32 parts = g_parts.load(std::memory_order_relaxed);
    const bool layered = !again && (parts & PartStill) != 0, hide = !again && !layered && (parts & PartHidden) != 0;
    if (!again) {
        const bool forget = s.forget.exchange(false, std::memory_order_relaxed);
        if (!hide && render::cheap::On(512)) s.hidden.Leave();
        else if (forget || !hide) s.hidden.Forget();
        if (!layered && s.still_set != nullptr) s.still.Forget(), s.still_set = nullptr;
        if (const auto names = s.layer.TakeRejected(); !names.empty()) s.still.Reject(names);
    }
    std::shared_ptr<const Drawable> before;
    {
        const std::scoped_lock lock{s.m};
        before = s.drawable;
    }
    v.pass = with.view_type, v.slot = with.view_type - 1, v.second_reference = with.second_reference;
    v.sampler = with.sampler != nullptr ? 1 : 0; // (pixel sampler 5, the one the cutout programs read: the pass's own, live14: 12,156 of 12,156 draws)
    out.with = with;
    struct Measuring { // (a measurement that is not drawn gives no answer)
        OwnState& s;
        u64 number{};
        ~Measuring() { if (number != 0) s.hidden.Drop(number); }
    } measuring{s};
    u32 probes = 0;
    Pass drawing;
    std::shared_ptr<Drawable> drawable;
    auto t = Clock::now();
    for (bool may_rest = (hide || layered) && before != nullptr;; may_rest = false) { // (the second time only when something in front of a resting caster changed)
        t = Clock::now();
        // casters all of whose sections are hidden, and which are what they were: not read, not described
        const auto& can_rest = layered ? s.still.Resting() : s.hidden.Resting();
        std::unordered_set<u64> rests;
        bool same = true;
        std::unordered_set<u64> casters;
        ViewFacts now;
        if (!Guarded([&] {
                ReadCamera(in.frame_view, now);
                // (last frame's casters, by their places in the list; when the list changed, by name)
                const bool placed = std::all_of(s.caster_places.begin(), s.caster_places.end(), [&](const auto& x) { return x.first < v.objects.size() && v.objects[x.first].id == x.second; });
                if (!placed) {
                    if (indexed) {
                        s.last_casters.clear();
                        for (const auto& place : s.caster_places) s.last_casters.insert(place.second);
                    }
                    s.caster_places.clear();
                    for (std::size_t i = 0; i < v.objects.size(); ++i) if (s.last_casters.contains(v.objects[i].id)) s.caster_places.emplace_back(i, v.objects[i].id);
                }
                for (std::size_t at = 0; at < s.caster_places.size() && same; ++at) {
                    const std::size_t i = s.caster_places[at].first;
                    const ObjectFact& o = v.objects[i];
                    if (at + 8 < s.caster_places.size()) PrefetchObject(s.caster_places[at + 8].second), Prefetch(v.objects[s.caster_places[at + 8].first].section_list);
                    if (o.detailed) continue;
                    if (may_rest && !can_rest.empty()) {
                        const Key k = s.mirror.KeyOf(o.id);
                        const auto it = can_rest.find(k.index);
                        if (it != can_rest.end() && it->second == k && before->objects.contains(o.id) && s.mirror.Unchanged(o, in.materials)) {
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
                        if (!indexed) casters.insert(v.objects[i].id);
                        s.caster_places.emplace_back(i, v.objects[i].id);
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
        if (!again && !indexed) s.last_casters = std::move(casters);

        t = Clock::now();
        const shadow::live::Scene& made = s.mirror.Get();
        std::vector<Key> resting;
        for (const Key& k : selection.casters) if (!rests.empty() && rests.contains(v.objects[made.ObjectOf(k)].id)) resting.push_back(k);
        // what Take compares with, and which materials the next frame publishes: made again only when a caster is new, gone or another than it was
        const bool known = again || (before != nullptr && before->objects.size() == selection.casters.size() && s.late_materials.load(std::memory_order_relaxed) == s.late_then &&
                           std::all_of(s.caster_places.begin(), s.caster_places.end(), [&](const auto& x) {
                               const auto it = before->objects.find(x.second);
                               return it != before->objects.end() && (rests.contains(x.second) || it->second.as == signature(x.first, x.second));
                           }));
        if (!known) {
            drawable = std::make_shared<Drawable>();
            drawable->objects.reserve(selection.casters.size());
            std::set<u64> materials;
            for (const auto& [id, m] : v.materials) materials.insert(id);
            for (const auto& [at, id] : s.caster_places) {
                if (!rests.contains(id)) {
                    drawable->objects[id] = {signature(at, id), v.objects[at].group != 0};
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
        auto target = made.target;
        target.prefer_visible_groups = igpu::Get().visible_groups;
        auto described = Describe(made.snap, selection, target); // (one section that cannot be drawn refuses the view)
        if (!ok(described)) return "plan refused: " + Text(std::get<Refusal>(described));
        drawing = std::get<Pass>(std::move(described));
        if (!known) for (const Skipped& x : drawing.skipped) drawable->objects[v.objects[made.ObjectOf(x.instance)].id].prepare = true;
        s.plan_describe.Add(Since(part)), part = Clock::now();
        if (CheckOn()) out.notes.clear(), KeepNotes(out, v, made, drawing);
        if (layered) {
            const std::uint64_t sampler = reinterpret_cast<u64>(with.sampler);
            const PassFacts facts{.camera = v.camera, .clip_from_world = v.clip_from_world, .second_reference = with.second_reference, .sampler = sampler, .depth = drawing.target.depth, .atlas = made.atlas, .size = drawing.target.size};
            const auto may_join = [&](const Packet& p) {
                const ReadsFound f = Reads(s, made, p, true);
                (f.there && f.watchable ? s.joined : s.kept_out).fetch_add(1, std::memory_order_relaxed);
                return StillLayer::Admission{f.there && f.watchable, f.content};
            };
            auto o = s.still.Apply(drawing, facts, resting, may_join);
            if (o.again) {
                s.woken.fetch_add(1, std::memory_order_relaxed);
                if (!may_rest) return "the resting casters do not settle";
                continue;
            }
            if (o.made) {
                auto set = std::make_shared<DrawSet>();
                const auto members = o.still.packets;
                std::string why = MakeSet(s, std::move(o.still), made, *set);
                if (why.empty()) {
                    if (const char* bad = s.layer.image.Make(Core::Vkb::Device::Instance().GetDevice(), Core::Vkb::Device::Instance().GetAllocator(), with.format)) why = bad;
                }
                if (!why.empty()) {
                    s.still.Forget(), s.still_set = nullptr;
                    return "the layer: " + why;
                }
                for (const Packet& p : members) {
                    DrawSet::Member m{.name = {p.instance, p.section}};
                    for (const Key& k : ReadsOf(p)) m.reads.push_back(static_cast<u32>(set->places.Find(k)));
                    set->members.push_back(std::move(m));
                }
                s.still_set = std::move(set), s.still_number = o.layer;
            }
            if (o.layer != 0) {
                if (s.still_set == nullptr || s.still_number != o.layer) return "the layer's own draws are not known";
                out.still = s.still_set, out.layer = o.layer;
            }
            s.left_out.fetch_add(o.left_out, std::memory_order_relaxed), s.left_out_triangles.fetch_add(o.left_out_indices / 3, std::memory_order_relaxed);
            s.rested.fetch_add(resting.size(), std::memory_order_relaxed), s.plan_hidden.Add(Since(part));
            break;
        }
        if (!hide) break;
        const auto o = s.hidden.Apply(drawing, s.probes.Free(), resting, [&](std::span<const Packet* const> p, std::span<u64> c) { ContentsOf(s, s.mirror.Get(), in.label, p, c); });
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
    if (!again && Fault(1)) return "a fault was asked for";
    const shadow::live::Scene& scene = s.mirror.Get();
    if (!in.owned) { // (a view that was taken reads what the last one read)
        for (const Packet& p : drawing.packets) if (!Reads(s, scene, p).there) return "something a section reads is not there";
    }
    if (!again && CheckOn() && s.frame % 4 == 0) {
        (void)Guarded([&] { // (read only)
            for (const auto& [id, g] : v.groups) {
                u64 h = 0xcbf29ce484222325ull, any = 0;
                if (g.records.address == 0) continue;
                for (u64 at = 0, n = std::min<u64>(g.records.bytes, u64{g.instances} * 128); at + 8 <= n; at += 8) {
                    const u64 x = NativeGuest::R<u64>(g.records.address + at);
                    h = (h ^ x) * 0x100000001b3ull, h ^= h >> 31, any |= x;
                }
                auto& l = s.group_looks[id];
                if (l.looks++ != 0) l.same += l.hash == h && l.instances == g.instances;
                l.hash = h, l.instances = g.instances, l.cull = g.cull, l.zero = any == 0;
            }
        });
    }
    decided();
    const auto compile = Clock::now();
    out.atlas = scene.atlas;
    if ((Core::TestDelay::RestBits() & 24) != 0 && in.viewer) LeaveUnseen(s, in, scene, drawing, (Core::TestDelay::RestBits() & 8) != 0);
    if (std::string why = MakeSet(s, std::move(drawing), scene, out.rest, g_tiles.load(std::memory_order_relaxed) != 0 && s.marks.Made()); !why.empty()) return why;
    for (const auto& [id, g] : v.groups) out.groups.emplace_back(id, g);
    s.plan_compile.Add(Since(compile)), s.plan.Add(Since(t));
    if (measuring.number != 0) out.measure = s.probes.open = std::exchange(measuring.number, 0), out.probes = s.probes.count = probes;
    if (drawable != nullptr) {
        const std::scoped_lock lock{s.m};
        s.drawable = std::move(drawable);
    }
    return {};
}

/// The plan as the pass's one job. Empty: submitted, `plan` is gone. `other`: the pass's values are not the plan's
/// True: the slot holds this light's map of less than a thirtieth of a second ago
bool Rests(OwnState& s, const Input& in, const PassIn& pass, const Core::Vkb::ViewImage& slot) {
    auto& k = s.kept;
    const std::scoped_lock lock{k.m};
    const bool promised = std::exchange(k.promised, false);
    const auto now = Clock::now();
    const double since = std::chrono::duration<double>(now - k.before).count();
    const bool same = k.image == slot.image && k.level == slot.range.baseMipLevel && k.slice == slot.range.baseArrayLayer && std::memcmp(&k.clip, &in.facts.clip_from_world, sizeof(k.clip)) == 0;
    constexpr double Step = 1.0 / 30;
    k.before = now, k.due += since;
    if ((Core::TestDelay::RestBits() & 4) != 0 && same && since < 0.25 && (promised || k.due < Step) && !pass.leave_one_out && !pass.packed_probe && pass.check == ~u64{0}) {
        s.maps_kept.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    s.promises_broken.fetch_add(promised, std::memory_order_relaxed);
    k.due = same ? std::clamp(k.due - Step, 0.0, Step) : (&s == &S(0) ? 0 : Step / 2); // (two lights take turns)
    k.image = slot.image, k.level = slot.range.baseMipLevel, k.slice = slot.range.baseArrayLayer, k.clip = in.facts.clip_from_world;
    return false;
}
std::string Submit(OwnState& s, const Input& in, const PassIn& pass, const PassValues& now, const Core::Vkb::ViewImage& slot, const Core::Vkb::Attachment& target, std::unique_ptr<Planned>& plan, Drawn& drawn, bool& other) {
    const auto t = Clock::now();
    other = !now.Same(plan->with);
    if (other) return "the pass came with other values";
    // the instance groups: their lists and records are in other buffers of their rings by now
    std::vector<std::pair<BufferFact, BufferFact>> moved;
    if (!Guarded([&] {
            for (const auto& [id, was] : plan->groups) {
                const GroupFact is = ReadGroup(id, now.view_type);
                const auto same = [&](const BufferFact& a, const BufferFact& b) {
                    if (a.bytes != b.bytes || a.stride != b.stride || (a.address != 0) != (b.address != 0)) other = true;
                    else if (a.address != b.address) moved.emplace_back(a, b);
                };
                other = other || is.instances != was.instances || is.cull != was.cull;
                same(was.records, is.records), same(was.list, is.list), same(was.args, is.args);
            }
        })) {
        return "a group could not be read";
    }
    if (other) return "an instance group changed";
    if (Rests(s, in, pass, slot)) {
        if (plan->measure != 0) s.probes.not_drawn.store(plan->measure, std::memory_order_release);
        const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
        auto job = std::make_unique<OwnJob>(s); // (the frame still has its two spotlight passes: the early hand-over counts them, render_core/frame_seal.h)
        job->keeps = true, job->serial = in.serial, job->slot = {target.image, target.view, vk::ImageLayout::eGeneral};
        job->work = VStream::Work::Draw, job->weight = 1, job->native = 1, job->plan = std::move(plan);
        VStream::Enqueue(std::move(job));
        return {};
    }
    for (auto& b : plan->rest.buffers) {
        for (const auto& [from, to] : moved) if (b.at == from) { b.at = to, s.groups_moved.fetch_add(1, std::memory_order_relaxed); break; }
    }
    // A job takes its game queue where it is made. Untagged, it would run ahead of what is held for the graphics queue's submit: the readers of the slot of the
    // frame before among it (own1 to own3 did: 449 untagged draws)
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    auto job = std::make_unique<OwnJob>(s);
    const bool rest = job->rest.FindTextures(plan->rest), still = plan->layer == 0 || job->still.FindTextures(*plan->still);
    if ((!rest || !still) && !pass.only_ours) return "an alpha texture has no 2D view";
    s.lost_textures.fetch_add(!rest || !still, std::memory_order_relaxed);
    if (!still) s.layer.Forget();
    const VkbVulkan::Instance& device = Core::Vkb::Device::Instance();
    MakeTimer(s);
    job->slot = {target.image, target.view, vk::ImageLayout::eGeneral}, job->slot_place = {slot.image, slot.range.baseMipLevel, slot.range.baseArrayLayer};
    job->layout = s.gpu_objects.Layout(), job->sampler = vk::Sampler{now.sampler}, job->alignment = device.StorageMinAlignment(), job->serial = in.serial, job->label = in.label, job->control = pass.leave_one_out, job->alone = pass.check == ~u64{0} && pass.packed_probe == nullptr;
    // (the control: the largest section. The second light's largest one stands behind others and its absence shows nowhere: there the four largest, of which the second and
    // the fourth are seen by some 290,000 and 390,000 texels in the cave - tests/scene_replay --light 2 --pieces, dataset two1)
    for (u32 n = pass.leave_one_out ? (&s == &S(0) ? 1 : 4) : 0; n != 0; --n) {
        const auto largest = [](std::vector<Command>& c) {
            auto best = c.end();
            for (auto it = c.begin(); it != c.end(); ++it) {
                const auto* d = std::get_if<cmd::Draw>(&*it);
                if (d != nullptr && (it == c.begin() || !std::holds_alternative<cmd::Probe>(*std::prev(it))) && (best == c.end() || std::get<cmd::Draw>(*best).count < d->count)) best = it;
            }
            return best;
        };
        auto a = largest(plan->rest.commands);
        if (plan->layer != 0) {
            auto own = std::make_shared<DrawSet>(*plan->still);
            const auto b = largest(own->commands);
            if (b != own->commands.end() && (a == plan->rest.commands.end() || std::get<cmd::Draw>(*a).count < std::get<cmd::Draw>(*b).count)) own->commands.erase(b), a = plan->rest.commands.end();
            plan->still = std::move(own);
        }
        if (a != plan->rest.commands.end()) plan->rest.commands.erase(a);
    }
    for (u32 slot=0; pass.packed_probe && slot<pass.probe_count; ++slot) {
        if (!pass.packed_probe[slot] || pass.only_ours || pass.leave_one_out ||
            plan->layer || !rest || pass.check==~u64{}) continue;
        // rope2: the one draw using the otherwise absent index buffer.
        // Never mutate the ordinary plan or issue its occlusion queries twice.
        auto side=std::make_unique<Planned>(*plan);
        auto& commands=side->rest.commands;
        std::erase_if(commands,[](const Command& c){return std::holds_alternative<cmd::Probe>(c);});
        // The two moving sections share an index range. Use distinct instance
        // keys within THIS plan and trace their game IDs, never a saved address.
        std::vector<Key> targets;
        for (const Command& c : commands) {
            const auto* d=std::get_if<cmd::Draw>(&c);
            if (d && d->first==48 && d->count==1527) targets.push_back(d->instance);
        }
        if (slot && (targets.size()<slot || targets.size()>2)) continue;
        if (slot) {
            const auto note=std::find_if(plan->notes.begin(),plan->notes.end(),
                [&](const auto& n){ return n.instance==targets[slot-1]; });
            if (note==plan->notes.end()) continue;
            std::fprintf(stderr,"section-object seq=%llu slot=%u object=%llx box=%s\n",
                (unsigned long long)pass.check,slot,(unsigned long long)note->object,note->place.dump().c_str());
        }
        // A fresh worker may lack several variants. Test that exact set on a
        // separate image only. Never match by mesh size alone or change the
        // ordinary comparison. Refuse ambiguous or incomplete attribution.
        const bool byObject=pass.missing && !pass.missing->empty();
        std::vector<unsigned> hits(byObject ? pass.missing->size() : 0);
        const auto removed=std::erase_if(commands,[&](const Command& c){
            const auto* d=std::get_if<cmd::Draw>(&c);
            if (byObject && d) {
                for (std::size_t i=0;i<hits.size();++i) {
                    const auto& m=(*pass.missing)[i];
                    if (m.first!=d->first || m.count!=d->count) continue;
                    if (std::any_of(plan->notes.begin(),plan->notes.end(),[&](const auto& n){
                        return n.instance==d->instance && n.object==m.object;
                    })) {
                        ++hits[i];
                        return true;
                    }
                }
                return false;
            }
            if (pass.versions) return false;
            if (slot) return d && d->first==48 && d->count==1527 && d->instance==targets[slot-1];
            return d && d->count==pass.probe_indices && d->first==0;
        });
        const bool matched=byObject ? removed==hits.size() &&
            std::all_of(hits.begin(),hits.end(),[](unsigned n){return n==1;}) : pass.versions ? ProbeVersions(commands,*plan,pass,unsigned(&s==&S(1))) : removed==1;
        if (pass.missing) std::fprintf(stderr,"unlearned-test seq=%llu named=%zu removed=%zu matched=%d light=%u\n",
            (unsigned long long)pass.check,hits.size(),std::size_t(removed),int(matched),unsigned(&s==&S(1)));
        if (matched && std::any_of(commands.begin(),commands.end(),[](const Command& c){
                return std::holds_alternative<cmd::Clear>(c);
            })) {
            side->measure=0;
            side->probes=0;
            auto test=std::make_unique<OwnJob>(s);
            test->slot=job->slot;
            test->slot_place=job->slot_place;
            test->layout=job->layout;
            test->sampler=job->sampler;
            test->alignment=job->alignment;
            test->serial=job->serial;
            test->label=job->label;
            test->control=true;
            test->rest=job->rest;
            test->work=VStream::Work::Draw;
            test->weight=std::max(1u,side->rest.draws);
            test->native=1;
            test->plan=std::move(side);
            VStream::Enqueue(std::move(test));
            VStream::Outcheck::Finish(std::exchange(pass.packed_probe[slot],nullptr));
        }
    }
    // Abort restores the diagnostic reference. That must happen BEFORE
    // the real candidate, or it would replace the result being judged.
    // The caller handles any refusal before reaching this point.
    for (u32 slot=0; pass.packed_probe && slot<pass.probe_count; ++slot)
        if (auto* unused=std::exchange(pass.packed_probe[slot],nullptr))
            VStream::Outcheck::Abort(unused,"unused shadow diagnostic");
    drawn.plant_lists = plan->rest.plant_lists, drawn.plant_direct = plan->rest.plant_direct;
    drawn.draws = plan->rest.draws, drawn.triangles = plan->rest.triangles;
    job->work = VStream::Work::Draw, job->weight = std::max(1u, drawn.draws), job->native = 1;
    job->plan = std::move(plan);
    if (!pass.leave_one_out) job->time = s.timer.Take(OursWhole);
    VStream::Enqueue(std::move(job));
    s.device.Add(Since(t));
    return {};
}
void PlannerThread(OwnState& s) {
    Common::SetCurrentThreadName("vkb:ShadowPlan");
    for (;;) {
        Input* in = nullptr;
        std::optional<PassValues> with;
        {
            std::unique_lock lock{s.m};
            s.plan_wanted.wait(lock, [&] { return s.to_plan != nullptr; });
            in = std::exchange(s.to_plan, nullptr), with = s.values;
        }
        const auto t = Clock::now();
        auto plan = std::make_unique<Planned>();
        std::string why = "no pass has shown its values yet";
        if (with) {
            const std::scoped_lock lock{s.worker};
            why = PlanView(s, *in, *with, *plan, false, [&] {
                {
                    const std::scoped_lock inner{s.m};
                    in->decided = true;
                }
                s.plan_done.notify_all();
            });
        }
        s.planner.Add(Since(t));
        {
            const std::scoped_lock lock{s.m};
            in->why = std::move(why), in->plan = in->why.empty() ? std::move(plan) : nullptr;
            in->pending = false;
        }
        s.plan_done.notify_all();
    }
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
    return on && !Core::C8::Verify::Paused();
}
bool Live() {
    return On() && g_live.load(std::memory_order_relaxed);
}
void SetLive(bool on) {
    g_live.store(on, std::memory_order_relaxed);
}
void SetLights(u32 n) {
    g_lights.store(std::clamp(n, 1u, MostLights), std::memory_order_relaxed);
}
u32 Lights() {
    return Live() ? g_lights.load(std::memory_order_relaxed) : 0;
}
void SetParts(u32 bits) {
    g_parts.store(bits, std::memory_order_relaxed);
}
void SetTiles(u32 bits) {
    g_tiles.store(bits, std::memory_order_relaxed);
}
void SetFaults(u32 bits) {
    g_faults.store(bits, std::memory_order_relaxed);
}
bool Take(u64 scene, u64 view, u64 frame_view, std::vector<u64>& rest) {
    rest.clear();
    if (!Live() || (g_parts.load(std::memory_order_relaxed) & PartPreparation) == 0 || Core::ShadowCensus::On() || Core::ShadowLive::On() || Core::TestDelay::ExtraFrames() != 0 || Core::C8::View::On() ||
        Core::C8::PassOn(Core::C8::Pass::Spot)) {
        return false; // (the others need the game's preparation)
    }
    const auto t = Clock::now();
    std::optional<u32> light;
    if (!Guarded([&] { light = PlaceOf(scene, view); }) || !light) return false;
    OwnState& s = S(*light);
    std::shared_ptr<const Drawable> known;
    {
        const std::scoped_lock lock{s.m};
        if (s.streak < StreakToTake || s.drawable == nullptr) return false;
        known = s.drawable;
    }
    bool mine = false;
    u32 fresh = 0, changed = 0;
    const bool read = Guarded([&] {
        using NativeGuest::R;
        if ((R<u8>(R<u64>(R<u64>(view + 0x198)) + 0x238) & 8) != 0 || !ReadPlainView(frame_view)) return;
        const u64 list = R<u64>(view + 0x1b0);
        static thread_local std::vector<u32> prepared, left;
        const auto a = render::Ask(known->objects, R<u32>(view + 0x1b8), [&](u32 i) { return R<u64>(list + 16ull * i); }, [&](u32 i) { PrefetchObject(R<u64>(list + 16ull * i)); }, ReadSignature, prepared, left);
        fresh = a.fresh, changed = a.changed;
        for (const u32 i : prepared) rest.push_back(R<u64>(list + 16ull * i));
        mine = fresh == 0 && changed == 0;
    });
    mine = mine && read;
    (mine ? s.taken : fresh != 0 ? s.not_taken_new : changed != 0 ? s.not_taken_changed : s.not_taken_other).fetch_add(1, std::memory_order_relaxed);
    if (mine) s.still_prepared.fetch_add(rest.size(), std::memory_order_relaxed);
    s.take.Add(Since(t));
    return mine;
}
std::optional<u32> LightOf(u64 frame_view) {
    for (u32 light = 0; light < MostLights; ++light) {
        OwnState& s = S(light);
        const std::scoped_lock lock{s.m};
        if (std::any_of(s.inputs.begin(), s.inputs.end(), [&](const Input& i) { return i.state == Input::State::Published && i.frame_view == frame_view; })) return light;
    }
    // (a frame whose plan was refused is not published any more, and its pass is the light's all the same: the first pass of a light shows the values without which
    // no plan is made. Launch two1: the second light was never attempted)
    for (u32 light = 0; light < MostLights; ++light) {
        OwnState& s = S(light);
        const std::scoped_lock lock{s.m};
        if (frame_view != 0 && std::find(s.records.begin(), s.records.end(), frame_view) != s.records.end()) return light;
    }
    return std::nullopt;
}
bool HasShortenedView(u64 first, u32 count) {
    for (u32 light=0;light<MostLights;++light) {
        OwnState& s=S(light);
        const std::scoped_lock lock{s.m};
        for(const auto& in:s.inputs)
            if(in.state==Input::State::Published && in.owned &&
               frame_passes::shadow_extent::InFrame(in.frame_view,first,count)) return true;
    }
    return false;
}
bool Owns(u64 frame_view) {
    const auto light = LightOf(frame_view);
    if (!light) return false;
    OwnState& s = S(*light);
    const std::scoped_lock lock{s.m};
    const auto it = std::find_if(s.inputs.begin(), s.inputs.end(), [&](const Input& i) { return i.state == Input::State::Published && i.owned && i.frame_view == frame_view; });
    if (it == s.inputs.end()) return false;
    if (!CheckOn() || !Core::C8::Verify::WantSlot(0)) return true; // (the frames to check are the same for every light)
    if (!it->completed) s.checks_missed.fetch_add(1, std::memory_order_relaxed);
    return !it->completed; // (a frame to check: the game's pass first, then ours, from the plan made without the game's preparation)
}
void Plan(u32 light) {
    OwnState& s = S(light);
    const std::scoped_lock lock{s.m};
    if (s.to_settle == nullptr) return;
    if (!std::exchange(s.runs, true)) std::thread{[&s] { PlannerThread(s); }}.detach();
    s.to_plan = s.to_settle, s.to_plan->pending = true, s.to_plan->decided = false;
    s.plan_wanted.notify_one();
}
bool Settle(u32 light) {
    if (Sharing() != Share::Off) batch.open = false;
    OwnState& s = S(light);
    const auto t = Clock::now();
    const bool wanted = CheckOn() && Core::C8::Verify::WantSlotWithin(2); // (the render thread comes to this frame one or two presents later)
    std::unique_lock lock{s.m};
    Input* in = std::exchange(s.to_settle, nullptr);
    if (in == nullptr) return false;
    if (render::NoShadowPlanWait() && in->owned && in->pending && !in->decided) return false; // (kill test, off: render_core/empty_gpu.h)
    s.plan_done.wait(lock, [&] { return !in->pending || in->decided; });
    s.settle.Add(Since(t));
    if (!in->decided) {
        const bool owned = std::exchange(in->owned, false);
        ++s.refused[owned ? "the game's preparation completed: " + in->why : in->why], s.streak = 0, in->state = Input::State::Free;
        s.forget.store(true, std::memory_order_relaxed), s.completed_refused.fetch_add(owned, std::memory_order_relaxed);
        return owned;
    }
    in->completed = in->owned && wanted;
    s.completed_for_check.fetch_add(in->completed, std::memory_order_relaxed);
    return in->completed;
}
void BeginLights() {
    if (Sharing() != Share::Off) {
        batch.scene = 0;
        batch.open = true;
    }
}
bool Publish(u64 scene, u64 view, u64 frame_view, bool taken) {
    if (!taken && !Live()) return false;
    Register();
    const auto t = Clock::now();
    std::optional<u32> light;
    bool cached = true;
    if (!Guarded([&] {
            using NativeGuest::R;
            light = PlaceOf(scene, view);
            cached = light && (R<u8>(R<u64>(R<u64>(view + 0x198)) + 0x238) & 8) != 0;
        }) || !light || cached) {
        return false;
    }
    OwnState& s = S(*light);
    for (u32 other = 0; other < MostLights; ++other) { // (whose view this record is from now on)
        OwnState& o = S(other);
        const std::scoped_lock lock{o.m};
        if (const auto it = std::find(o.records.begin(), o.records.end(), frame_view); other != *light && it != o.records.end()) *it = 0;
        else if (other == *light && it == o.records.end()) o.records[o.next_record++ % o.records.size()] = frame_view;
    }
    Input* in = nullptr;
    std::shared_ptr<const std::vector<u64>> known;
    {
        std::unique_lock lock{s.m};
        for (Input& i : s.inputs) if (i.state == Input::State::Published && i.frame_view == frame_view) in = &i; // (its pass never came)
        for (Input& i : s.inputs) if (in == nullptr && i.state == Input::State::Free) in = &i;
        for (Input& i : s.inputs) if (i.state == Input::State::Published && (in == nullptr || (in->state == Input::State::Published && in->frame_view != frame_view && i.serial < in->serial))) in = &i;
        if (in == nullptr) {
            s.not_published.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        s.plan_done.wait(lock, [&] { return !in->pending; });
        if (in->plan != nullptr && in->plan->measure != 0) s.probes.not_drawn.store(in->plan->measure, std::memory_order_release);
        in->state = Input::State::Writing, in->plan = nullptr, in->completed = false, known = s.known_materials;
    }
    Core::Vkb::TrackContents();
    in->label = Core::Vkb::ContentLabel();
    in->materials.clear();
    const bool share = Sharing() != Share::Off && batch.open && taken && Lights() == MostLights;
    const bool first = share && *light == 0;
    const bool second = share && *light == 1 && batch.scene == scene && scene != 0;
    if (Sharing() != Share::Off && !first) batch.open = false;
    if (first) batch.scene = 0;
    const bool read = Guarded([&] {
        using NativeGuest::R;
        ViewFacts& facts = in->facts;
        in->viewer.reset();
        if (const u64 main = R<u64>(scene + 0x1bb28); main != 0) {
            Mat44 m;
            for (std::size_t i = 0; i < 16; ++i) m[i] = R<float>(main + 0x10 + 4 * i);
            in->viewer = m;
        }
        if (first) {
            batch.list = R<u64>(scene + 0x88);
            ReadLightOnly(view, facts);
            ReadHeads(scene, [&](u32 n) { batch.heads.resize(n); },
                      [&](u32 i) -> ObjectFact& { return batch.heads[i]; });
            facts.objects = batch.heads;
        } else if (second) {
            bool match = batch.list == R<u64>(scene + 0x88) && batch.heads.size() == R<u32>(scene + 0x90);
            for (std::size_t i = 0; match && i < batch.heads.size(); ++i)
                match = batch.heads[i].id == R<u64>(batch.list + 8ull * i);
            const bool audit = Sharing() == Share::Audit || CheckOn();
            if (!match || audit) ReadViewHeads(scene, view, facts);
            else ReadLightOnly(view, facts);
            if (!match) ++s.list_misses;
            else {
                if (audit) {
                    s.audited_heads += batch.heads.size();
                    for (std::size_t i = 0; i < batch.heads.size(); ++i) {
                        auto& fresh = facts.objects[i];
                        fresh.sections.clear(); // ReadObjectHead leaves scratch space from the previous plan.
                        const auto& saved = batch.heads[i];
                        if (fresh != saved || std::memcmp(&fresh.box,&saved.box,sizeof saved.box) ||
                            std::memcmp(&fresh.world,&saved.world,sizeof saved.world)) {
                            ++s.changed_heads;
                            match = false;
                        }
                    }
                }
                if (match) {
                    facts.objects = batch.heads;
                    ++s.shared_views;
                    s.shared_heads += batch.heads.size();
                }
            }
        } else ReadViewHeads(scene, view, facts);
        ReadCamera(frame_view, facts);
    });
    if (first && read) batch.scene = scene;
    if (read && known != nullptr) {
        for (const u64 id : *known) { // (one guard each: a material that is gone must not cost the others)
            MaterialFact m;
            bool whole = false;
            if (Guarded([&] { for (u32 n = 0; n < 4 && !whole; ++n) m = {}, whole = ReadMaterial(id, m); }) && whole) in->materials.emplace(id, m);
        }
    }
    const std::scoped_lock lock{s.m};
    in->state = read ? Input::State::Published : Input::State::Free;
    in->frame_view = frame_view, in->serial = ++s.serial, in->owned = taken, s.to_settle = read ? in : nullptr;
    (read ? s.published : s.not_published).fetch_add(1, std::memory_order_relaxed);
    s.publish.Add(Since(t));
    return read;
}
bool BothStarted() {
    return Live() && S(0).views.load()>=32 && S(1).views.load()>=32;
}
bool PublishedFor(u32 light, u64 frame_view) {
    OwnState& s = S(light);
    const std::scoped_lock lock{s.m};
    return std::any_of(s.inputs.begin(), s.inputs.end(), [&](const Input& i) {
        return i.state == Input::State::Published && i.frame_view == frame_view;
    });
}
static void ReadPass(OwnState& s, const PassIn& pass, PassValues& now, Core::Vkb::ViewImage& slot,
                     Core::Vkb::Attachment& target, std::string& why) {
    if (!Core::Vkb::ViewImageFor(pass.dsv_view, slot) || !Core::Vkb::AttachmentFor(pass.dsv_view, vk::Format::eUndefined, {}, target) || !target.view) {
        why = "the slot's depth view is not known";
    } else if (slot.width != Gpu::Size() || slot.height != Gpu::Size() || slot.samples != 1 || (slot.format != vk::Format::eD32Sfloat && slot.format != vk::Format::eD32SfloatS8Uint)) {
        why = "the slot does not match the selected square D32 target";
    } else {
        now.format = slot.format;
        const auto look = Core::Vkb::Aa::LookFor(0);
        if (pass.sampler_object != 0 && !Guarded([&] { now.sampler = static_cast<VkSampler>(Core::Vkb::SamplerFor(pass.sampler_object, false, look.bias_q, look.aniso)); })) {
            why = "the sampler could not be made";
        } else {
            const std::scoped_lock lock{s.m};
            s.values = now;
        }
    }
}
bool ObserveFallback(u32 light, const PassIn& pass) {
    OwnState& s = S(light);
    PassValues now{.view_type=pass.view_type,.second_reference=pass.second_reference};
    Core::Vkb::ViewImage slot;
    Core::Vkb::Attachment target;
    std::string why;
    ReadPass(s,pass,now,slot,target,why);
    const std::scoped_lock lock{s.m};
    // Settle already counts the refusal. Measure actual serial calls separately.
    ++s.serial_calls;
    if (!why.empty()) ++s.serial_unobserved;
    s.streak=0;
    return why.empty();
}
bool PromiseRest(u32 light) {
    if ((Core::TestDelay::RestBits() & 4) == 0 || !On() || !Live() || light >= Lights()) return false;
    OwnState& s = S(light);
    const std::scoped_lock lock{s.kept.m};
    const double since = std::chrono::duration<double>(Clock::now() - s.kept.before).count();
    s.kept.promised = s.kept.image && since < 0.1 && s.kept.due + since < 1.0 / 30;
    s.promises.fetch_add(s.kept.promised, std::memory_order_relaxed);
    return s.kept.promised;
}
bool Draw(const PassIn& pass, Drawn& out) {
    OwnState& s = S(LightOf(pass.frame_view).value_or(0)); // (a view nobody planned: counted with the first light's refusals)
    const auto t = Clock::now();
    out = {};
    Input* in = nullptr;
    {
        std::unique_lock lock{s.m};
        for (Input& i : s.inputs) {
            if (i.state != Input::State::Published || i.frame_view != pass.frame_view) continue;
            if (in != nullptr) (in->serial < i.serial ? *in : i).state = Input::State::Free;
            if (in == nullptr || in->serial < i.serial) in = &i;
        }
        if (in != nullptr) in->state = Input::State::Taken;
        if (in != nullptr && in->pending) {
            const auto wait = Clock::now();
            s.plan_done.wait(lock, [&] { return !in->pending; });
            s.late_plan.Add(Since(wait));
        }
    }
    // the pass's own values; the next plan takes them
    PassValues now{.view_type = pass.view_type, .second_reference = pass.second_reference};
    Core::Vkb::ViewImage slot;
    Core::Vkb::Attachment target;
    std::string why = in == nullptr ? "the frame was not planned" : "";
    u64 measure = in != nullptr && in->plan != nullptr ? in->plan->measure : 0;
    ReadPass(s,pass,now,slot,target,why);
    if (why.empty() && pass.only_ours && Fault(8)) why = "a fault was asked for";
    if (why.empty()) {
        std::unique_ptr<Planned> plan = std::move(in->plan);
        bool other = plan == nullptr || Fault(2);
        if (plan != nullptr && pass.check != ~u64{0}) NoteCheck(s, *in, pass, *plan);
        why = other ? "a fault was asked for" : Submit(s, *in, pass, now, slot, target, plan, out, other);
        if (other) { // (this frame's plan for this pass: its facts are still ours)
            plan = std::make_unique<Planned>();
            {
                const std::scoped_lock lock{s.worker};
                why = PlanView(s, *in, now, *plan, true, [] {});
            }
            if (why.empty()) why = Submit(s, *in, pass, now, slot, target, plan, out, other);
            (why.empty() ? s.replanned : s.replan_refused).fetch_add(1, std::memory_order_relaxed);
            if (measure != 0) s.probes.not_drawn.store(std::exchange(measure, 0), std::memory_order_release);
        }
    }
    if (!why.empty() && measure != 0) s.probes.not_drawn.store(measure, std::memory_order_release);
    if (!why.empty()) {
        const std::scoped_lock kept{s.kept.m};
        s.kept.image = nullptr;
    }
    if (!why.empty() && pass.only_ours) { // nobody can draw the view any more: no shadow of it in this frame, and not another frame's
        const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
        why = (Core::Vkb::ClearDepthStencil(pass.dsv_view, 1, 1.f, 0) ? "CLEARED: " : "NOT EVEN CLEARED: ") + why;
        s.cleared.fetch_add(1, std::memory_order_relaxed);
    }
    const std::scoped_lock lock{s.m};
    if (in != nullptr) in->state = Input::State::Free;
    if (!why.empty()) {
        ++s.refused[why], out = {}, s.streak = 0;
        if (in != nullptr) s.forget.store(true, std::memory_order_relaxed);
        return false;
    }
    ++s.streak;
    if (out.plant_lists) s.plant_lists.fetch_add(out.plant_lists, std::memory_order_relaxed);
    if (out.plant_direct) s.plant_direct.fetch_add(out.plant_direct, std::memory_order_relaxed);
    s.views.fetch_add(1, std::memory_order_relaxed), s.draws.fetch_add(out.draws, std::memory_order_relaxed);
    s.total.Add(Since(t));
    return true;
}
namespace {
PassTimer::Ticket BeginGame(u32 slot) {
    if (!On() || slot > 1 || !Core::Vkb::Device::Ready()) return {};
    OwnState& s = S();
    MakeTimer(s), PollTimes(s);
    const auto ticket = s.timer.Take(slot == 0 ? GameSlot0 : GameSecondLight);
    if (ticket) {
        const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
        VStream::Defer(VStream::Work::Other, [ticket](vk::CommandBuffer cmd) { VStream::OwnMemoryOnly(), VStream::BreakPass(cmd), S().timer.Start(cmd, ticket); });
    }
    return ticket;
}
} // namespace
GameTimer::GameTimer(u32 slot) {
    const auto ticket = BeginGame(slot);
    place_ = ticket.place, number_ = ticket.number;
}
GameTimer::~GameTimer() {
    const PassTimer::Ticket ticket{place_, number_};
    if (!ticket) return;
    Core::Vkb::Graphics::FlushBatch(); // (the pass's last draws)
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    VStream::Defer(VStream::Work::Other, [ticket](vk::CommandBuffer cmd) { VStream::OwnMemoryOnly(), VStream::BreakPass(cmd), S().timer.Mark(cmd, ticket, 1), S().timer.Finish(cmd, ticket, 2); });
}
void NoteCompletion(u32 light, u64 ns) {
    S(light).completion.Add(ns);
}
void NotePreparation(u32 light, u64 ns, bool taken) {
    (taken ? S(light).preparation_ours : S(light).preparation_theirs).Add(ns);
}
void AddGameCull(u64 ns, u64 views) {
    S().game_cull_ns.fetch_add(ns, std::memory_order_relaxed), S().game_cull_views.fetch_add(views, std::memory_order_relaxed);
}
void NoteHandOver(u32 light, u64 ns, bool taken) {
    (taken ? S(light).hand_over_ours : S(light).hand_over_theirs).Add(ns);
}
void NoteOriginal(u64 ns) {
    S().original.Add(ns);
}
namespace {
json ReportOf(OwnState& s) {
    json refused = json::object();
    {
        const std::scoped_lock lock{s.m};
        for (const auto& [why, n] : s.refused) refused[why] = n;
    }
    json hidden, why_still, groups = json::array();
    StillLayer::Counts still;
    PollTimes(s);
    {
        const std::scoped_lock lock{s.worker};
        still = s.still.Now();
        for (const auto& [id, g] : s.group_looks) groups.push_back({{"instances", g.instances}, {"cull", g.cull}, {"looks", g.looks}, {"same_as_the_look_before", g.same}, {"all_zero", g.zero}});
        const auto named = [](const auto& names, const auto& n) { json j = json::object(); for (std::size_t i = 0; i < names.size(); ++i) j[names[i]] = n[i]; return j; };
        json now = json::object();
        for (std::size_t i = 0; i < still.now.size(); ++i) now[StillLayer::StateNames[i]] = {{"sections", still.now[i].sections}, {"triangles", still.now[i].indices / 3}};
        why_still = {{"views", still.frames}, {"tries", still.tries}, {"not_worth_a_copy", still.unworthy}, {"settled_again", still.settled}, {"alpha_changes", still.alpha_changes}, {"refused", still.refused}, {"resets", named(StillLayer::FactNames, still.resets)}, {"changed", named(StillLayer::ChangeNames, still.changed)},
                     {"changed_members", named(StillLayer::ChangeNames, still.changed_members)}, {"members_gone", still.gone}, {"members_rejected", still.rejected}, {"now", now}};
        const auto& n = s.hidden.Now();
        hidden = {{"holds", n.holds}, {"still", n.still}, {"hidden", n.hidden}, {"witnesses", n.witnesses}, {"measured", n.measured}, {"delivered", n.delivered}, {"dropped", n.dropped}, {"broken", n.broken}, {"rewritten", n.rewritten}, {"contradicted", n.contradicted}, {"contents_unknown", s.contents_unknown.load()}, {"contents_asked", s.contents_asked.load()}};
    }
    json checks = json::array(), unwatched = json::array();
    {
        const std::scoped_lock lock{s.m};
        checks = s.checks, unwatched = s.unwatched;
    }
    const auto per_view = [&](const std::atomic<u64>& a) { return s.views != 0 ? static_cast<double>(a) / static_cast<double>(s.views) : 0.0; };
    return {{"on", On()}, {"live", Live()}, {"check", CheckOn()}, {"published", s.published.load()}, {"not_published", s.not_published.load()}, {"views_drawn", s.views.load()}, {"maps_kept", s.maps_kept.load()}, {"promises", s.promises.load()}, {"promises_broken", s.promises_broken.load()},
            {"shared_views", s.shared_views.load()}, {"shared_heads", s.shared_heads.load()}, {"audited_heads", s.audited_heads.load()},
            {"changed_heads", s.changed_heads.load()}, {"list_misses", s.list_misses.load()},
            {"shadow_extent", Gpu::Size()}, {"plant_lists", s.plant_lists.load()}, {"plant_direct", s.plant_direct.load()},
            {"views_left_to_the_game", refused}, {"serial_calls", s.serial_calls.load()}, {"serial_unobserved", s.serial_unobserved.load()}, {"draws_per_view", per_view(s.draws)}, {"second_selection", s.second_selection.load()}, {"late_materials", s.late_materials.load()}, {"lists_made", s.rebuilt.load()},
            {"lost_buffers", s.lost_buffers.load()}, {"views_without_a_texture", s.lost_textures.load()}, {"host_buffers_per_view", per_view(s.host_buffers)}, {"records_edited_per_view", {{"all", per_view(s.edits)}, {"instances", per_view(s.edited_instances)}, {"meshes", per_view(s.edited_meshes)}, {"materials", per_view(s.edited_materials)}}},
            {"parts", g_parts.load()}, {"tiles", {{"on", g_tiles.load()}, {"made", s.marks.Made()}, {"restored", s.tiles_restored.load()}, {"whole", s.tiles_whole.load()}, {"compared", s.tiles_compared.load()}, {"groups_by_box", s.groups_by_box.load()}, {"groups_by_pixel", s.groups_by_pixel.load()}, {"looked", s.marks.Looked()}, {"texels_that_differ", s.marks.Differ()}}}, {"taken", s.taken.load()}, {"lost_views", s.cleared.load()}, {"faults", g_faults.load()},
            {"recovery", {{"preparation_completed_in_the_frame", s.completed_refused.load()}, {"planned_again_for_other_values", s.replanned.load()}, {"planned_again_in_vain", s.replan_refused.load()}, {"slots_cleared", s.cleared.load()},
                          {"unseen_casters", {{"views", s.unseen.views.load()}, {"planes", s.unseen.planes.load()}, {"packets", s.unseen.packets.load()}, {"unseen", s.unseen.unseen.load()}, {"triangles", s.unseen.indices.load() / 3}, {"unseen_triangles", s.unseen.unseen_indices.load() / 3}, {"not_asked", s.unseen.not_asked.load()}, {"seen_part_permille", s.unseen.seen_permille.load()}}},
                          {"runs", {{"frames", s.runs_frames.load()}, {"triangles", s.runs_triangles.load()}, {"kept", s.runs_kept.load()}, {"without_boxes", s.runs_unknown.load()}, {"ranges", s.runs_ranges.load()}, {"meshes", s.runs_meshes.load()}, {"ready", s.runs_ready.load()}, {"refused", s.runs_refused.load()}, {"changed", s.runs_changed.load()}, {"choice", s.runs_choice.Total()}}}, {"draws_left_out", s.draws_left_out.load()}, {"group_buffers_moved", s.groups_moved.load()}}},
            {"group_records", groups}, {"first_unwatched", unwatched}, {"check_of_taken_views", {{"preparation_completed_behind_our_plan", s.completed_for_check.load()}, {"wanted_but_not_completed", s.checks_missed.load()}}},
            {"still", {{"holds", still.holds}, {"sections", still.members}, {"triangles", still.indices / 3}, {"layers_made", still.made}, {"lost_members", still.lost_members}, {"grown", still.grown}, {"forgotten", still.forgotten}, {"too_small", still.too_small}, {"asked_to_join", {{"joined", s.joined.load()}, {"kept_out", s.kept_out.load()}, {"not_there", s.unwatchable[0].load()}, {"a_texture", s.unwatchable[1].load()}, {"in_place_no_engine_buffer", s.unwatchable[2].load()}, {"in_place", s.unwatchable[3].load()}, {"written_by_the_gpu", s.unwatchable[4].load()}}},
                       {"copied", s.layer.n.copied.load()}, {"drawn_into_it", s.layer.n.made.load()}, {"drawn_only", s.layer.n.drawn.load()}, {"contents_changed", s.layer.n.rewritten.load()}, {"reads_changed", {{"another_object", s.layer.n.other_object.load()}, {"moved", s.layer.n.moved.load()}, {"buffer_written", s.layer.n.written_buffer.load()}, {"texture_written", s.layer.n.written_texture.load()}}}, {"members_sent_away", s.layer.n.rejected.load()}, {"sent_away_because", {{"it_kept_changing", s.layer.n.sent_changing.load()}, {"not_there", s.layer.n.sent_not_there.load()}, {"not_watchable", s.layer.n.sent_not_watchable.load()}}}, {"why", why_still},
                       {"unannounced_writes", s.layer.n.unannounced.load()}}},
            {"gpu_us", {{"the_games_slot_0", s.gpu[GameSlot0].Mean()}, {"the_games_second_light", s.gpu[GameSecondLight].Mean()}, {"ours_whole", s.gpu[OursWhole].Mean()}, {"ours_copy", s.gpu[OursCopy].Mean()}, {"ours_rest_after_copy", s.gpu[OursCopyRest].Mean()},
                        {"ours_layer_drawn", s.gpu[OursMake].Mean()}, {"ours_rest_after_layer", s.gpu[OursMakeRest].Mean()}}}, {"still_prepared_objects_per_taken_view", s.taken != 0 ? static_cast<double>(s.still_prepared) / static_cast<double>(s.taken) : 0.0},
            {"not_taken", {{"a_new_caster", s.not_taken_new.load()}, {"a_changed_caster", s.not_taken_changed.load()}, {"the_view", s.not_taken_other.load()}}},
            {"hidden", {{"left_out_per_view", per_view(s.left_out)}, {"triangles_left_out_per_view", per_view(s.left_out_triangles)}, {"measuring_views", s.measuring.load()}, {"resting_casters_per_view", per_view(s.rested)}, {"woken", s.woken.load()}, {"left_out", s.left_out.load()}, {"now", hidden}}},
            {"checks", std::move(checks)},
            {"us_per_view", {{"scene_thread_publish", s.publish.Mean()}, {"planner_thread", s.planner.Mean()}, {"scene_thread_waits_for_it", s.settle.Mean()}, {"completing_the_games_preparation", s.completion.Mean()}, {"worker_details", s.details.Mean()}, {"worker_scene_and_selection", s.sync.Mean()}, {"worker_plan", s.plan.Mean()},
                             {"cull_by_the_game", s.game_cull_views.load() != 0 ? static_cast<double>(s.game_cull_ns.load()) / 1e3 / static_cast<double>(s.game_cull_views.load()) : 0.0}, {"plan_lists", s.plan_lists.Mean()}, {"plan_describe", s.plan_describe.Mean()}, {"plan_hidden", s.plan_hidden.Mean()}, {"plan_contents", s.plan_contents.Mean()}, {"plan_compile", s.plan_compile.Mean()}, {"worker_device", s.device.Mean()}, {"worker_total", s.total.Mean()}, {"resolver_buffers", s.prepare.Mean()}, {"recorder_encode", s.encode.Mean()},
                             {"worker_total_of_the_games_own_path", s.original.Mean()},
                             {"preparation_by_the_game", s.preparation_theirs.Mean()}, {"preparation_when_taken", s.preparation_ours.Mean()}, {"take", s.take.Mean()},
                             {"hand_over_of_the_game", s.hand_over_theirs.Mean()}, {"hand_over_when_taken", s.hand_over_ours.Mean()}}},
            {"totals", {{"planner", s.planner.Total()}, {"settle", s.settle.Total()}, {"late_plan", s.late_plan.Total()}, {"completion", s.completion.Total()}, {"gpu_game_slot0", s.gpu[GameSlot0].Total()}, {"gpu_game_second", s.gpu[GameSecondLight].Total()}, {"gpu_ours_whole", s.gpu[OursWhole].Total()},
                        {"gpu_ours_copy", s.gpu[OursCopy].Total()}, {"gpu_ours_copy_rest", s.gpu[OursCopyRest].Total()}, {"gpu_ours_make", s.gpu[OursMake].Total()}, {"gpu_ours_make_rest", s.gpu[OursMakeRest].Total()}, {"publish", s.publish.Total()}, {"worker", s.total.Total()}, {"resolver", s.prepare.Total()}, {"encode", s.encode.Total()}, {"game_worker", s.original.Total()}, {"details", s.details.Total()}, {"sync", s.sync.Total()}, {"plan", s.plan.Total()}, {"plan_lists", s.plan_lists.Total()}, {"plan_describe", s.plan_describe.Total()}, {"plan_hidden", s.plan_hidden.Total()}, {"plan_compile", s.plan_compile.Total()}, {"device", s.device.Total()}, {"preparation_game", s.preparation_theirs.Total()}, {"preparation_taken", s.preparation_ours.Total()}, {"hand_over_game", s.hand_over_theirs.Total()},
                        {"hand_over_taken", s.hand_over_ours.Total()}}}};
}
} // namespace
json Report() { // (the first light's as ever; the second's beside it, with the GPU time of the game's pass for it, which the first one's timer takes)
    json all = ReportOf(S());
    all["lights"] = g_lights.load();
    if (g_lights.load() > 1 || S(1).published.load() != 0) {
        json second = ReportOf(S(1));
        second["totals"]["gpu_game"] = all["totals"]["gpu_game_second"];
        all["second_light"] = std::move(second);
    }
    if (On() && std::string_view{std::getenv("TLG_SHADOW_OWN")} == "check") all["pictures"] = VStream::Outcheck::Report(); // (the raw comparisons, by view: 0x60000 the first light, 0x60001 the second)
    return all;
}
} // namespace Core::ShadowOwn
