// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/render_core/empty_gpu.h"
#include "native/render_core/cheap.h"
#include "native/render_core/moved_on.h"
#include "geometry_live/runs.h"
#include "geometry_live/own.h"
#include "geometry_live/exit.h"
#include "native/native_vkb_pins.h"
#include "native/native_zpass_gen.h"
#include "lighting_live/camera_depth.h"
#include "lighting_live/check.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>
#include <nlohmann/json.hpp>
#include "common/thread.h"
#include "geometry_live/capture.h"
#include "geometry_live/plan.h"
#include "geometry_live/programs.h"
#include "geometry_live/reader.h"
#include "geometry_live/leading_scene.h"
#include "geometry_live/forward_gpu.h"
#include "geometry_live/verdict.h"
#include "native/native_gpu_costs.h"
#include "native/native_c8.h"
#include "native/native_c8_view.h"
#include "native/native_coord_trace.h"
#include "native/native_m5_inputs.h"
#include "native/native_debug_server.h"
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/native_render_scene.h"
#include "native/native_test_delay.h"
#include "native/native_vkb.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
#include "render_core/takeover.h"
#include "render_gpu/host_buffer.h"
#include "render_gpu/timer.h"
#include "shadow_live/reader.h"
#include "native/native_capture.h"

namespace Core::GeometryOwn {
using namespace geometry;
using namespace geometry::live;
using namespace Core::GeometryLive;
using json = nlohmann::json;
using render::gpu::HostBuffer;
using render::gpu::PassTimer;
namespace VStream = Core::Vkb::Stream;
namespace Costs = Core::Vkb::GpuCosts;
namespace {
using Clock = std::chrono::steady_clock;
u64 Since(Clock::time_point t) { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }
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
};
int ForwardMode() {
    static const int mode=[] {
        auto p=std::getenv("TLG_FORWARD_DEPTH");
        return p && !std::strcmp(p,"check") ? 1 : p && !std::strcmp(p,"1") ? 2 : 0;
    }();
    return mode;
}
thread_local std::shared_ptr<Planned> forwardPlan;
thread_local std::shared_ptr<std::vector<forward_scene::Section>> colourPlan,leadingPlan;
thread_local u64 colourCamera{};
thread_local std::shared_ptr<const u8> colourGeneration;
struct SortedStats {
    std::atomic<u64> checks{},wrong{},visible{},issued{},recorded{},last{},game{},early{},late{},refused{};
    Meter nativeCpu,gameCpu;
};
SortedStats& CS() {static auto* counters=new SortedStats;return *counters;}
struct LeadingStats : SortedStats {
    std::atomic<u64> draws{},fallback{},reservations{},materials{},lateMaterials{},signatures{};
};
LeadingStats& LS() {static auto* counters=new LeadingStats;return *counters;}
struct ForwardStats {
    std::atomic<u64> checks{}, wrong{}, controls{}, effect{}, issued{}, recorded{}, completedValue{}, refused{}, failed{}, early{}, late{};
};
ForwardStats& FS() { static auto* f=new ForwardStats; return *f; }
constexpr u32 TargetCount = Colours + 1, DepthTarget = Colours;
enum class Mode : u8 { Off, Check, Own, Verify };
constexpr u32 PartTake = 1, PartRead = 2, PartTwice = 4; ///< TLG_GBUFFER_PARTS
enum Timed : u32 { GameDepth, GameColour, OurDepth, OurColour, OurSorted, GameSorted, OurLeading, GameLeading, TimedCount };

thread_local u64 exitView{};
thread_local std::optional<lighting::GeometryExit> publishedExit;
bool NativeExit() {
    static const bool enabled=[] {
        const auto* key=std::getenv("TLG_LIGHT_EXIT");
        return key && key[0]=='1';
    }();
    return enabled;
}
struct Input {
    std::vector<u64> order;
    std::vector<SharedBatch> shared;
    std::optional<lighting::GeometryExit> exit;
    bool secondary{};

    enum class State : u8 { Free, Writing, Reading, Pending, Planned, Taken };
    State state{State::Free};
    u64 frame_view{}, serial{};
    // read on the planner's thread while the scene thread works on under the same lock
    enum Gate : u32 { Closed, Open, Abandoned };
    u64 scene{}, cull_view{};
    std::atomic<u32> gate{Closed};
    bool foreign{};             ///< another list of the view left batches in ours
    bool read{};                ///< (OwnState::m) the scene is not looked at any more, and `owned` is final
    bool asked{};               ///< the game has not prepared `left`
    u32 listed{};
    std::vector<u32> rest, left; ///< places in the camera's first list
    bool twice{};
    std::vector<ShadowLive::Signature> states;
    bool owned{};               ///< ours must draw: the game cannot any more
    bool bypassed{};            ///< planned while the game's preparation was missing
    bool compare{};
    Facts facts;
    std::vector<u64> engine_order; ///< compared frames only
    u32 faults{};
    std::shared_ptr<Planned> plan;
    std::string why;
};
/// The pass's targets, as the engine has bound them
struct TargetSet {
    std::array<u64, TargetCount> view{};
    std::array<Core::Vkb::ViewImage, TargetCount> image;
    u32 width{}, height{};
};
using SamplerSet = std::array<vk::Sampler, 16>;
/// What a plan's names are in the device
struct Bound {
    std::vector<BufferBinding> buffers;
    std::vector<ImageBinding> images;
    std::array<SamplerSet, 2> samplers{};
};
/// What was planned once: the game need not prepare it as long as it is this
struct KnownBody {
    ShadowLive::Signature as;
    bool prepare{}; ///< other passes read what the game prepares of it
    u64 shape{};
};
/// Geometry may sit unsubmitted while the global ring turns over. Store
/// its constants separately so even the ring's pressure timeout cannot
/// overwrite them. A canceled job drops them with its ordinary destructor.
struct Blocks {
    std::shared_ptr<HostBuffer> allocation;
    std::vector<u64> at;
    [[nodiscard]] bool Put(const Pass& p, u64 align) {
        u64 used = 0;
        for (const auto& b : p.blocks) at.push_back(used), used += (b.bytes + align - 1) & ~(align - 1);
        allocation = std::make_shared<HostBuffer>();
        if (!allocation->Make(Core::Vkb::Device::Instance().GetAllocator(), std::max<u64>(used, align), HostBuffer::For::Shaders)) return false;
        for (u32 i = 0; i < p.blocks.size(); ++i) Write(i, p.Bytes(i));
        return true;
    }
    void Write(u32 block, std::span<const u8> bytes) const { std::memcpy(allocation->As<u8>() + at[block], bytes.data(), bytes.size()); }
};
using PairBlocks = std::array<Blocks, 2>;

struct OwnState {
    std::atomic<Mode> mode{Mode::Off};
    std::atomic<u32> faults{0}, every{8}, parts{PartTake | PartRead}, streak{0};
    std::string log;
    Programs programs;
    std::once_flag opened;
    bool device_ready{};
    u64 alignment{256};

    std::mutex m;
    std::condition_variable planned, wanted;
    std::array<Input, 4> inputs;
    std::deque<Input*> to_plan;
    std::function<void()> extra_plan;
    u64 serial{};
    bool runs{};
    u32 width{}, height{}; ///< of the targets the last pass had
    std::map<std::string, u64> not_taken, completed, late;
    std::mutex known_m;
    std::unordered_map<u64, KnownBody> known; ///< (known_m) bodies of plans that held
    Input* on_scene{};                        ///< the scene thread's: the frame whose snapshot is being made
    std::map<std::string, u64> refused, programs_refused;
    Mirror mirror; ///< the planner thread's
    render::runs::Cache cut_runs; ///< the planner thread's
    struct { Input input; bool have{}; Mirror mirror; render::runs::Cache cut; Meter plan; u64 drawn{}, without{}, moved{}, moved_skinned{}; std::map<std::string, u64> refused; std::shared_ptr<Planned> step_plan; } extra; ///< (render thread) the last tick, for its extra frames
    Meter runs_choice;
    std::atomic<u64> runs_frames{0}, runs_triangles{0}, runs_kept{0}, runs_unknown{0}, runs_ranges{0}, runs_meshes{0}, runs_ready{0}, runs_refused{0}, runs_changed{0};

    // the render thread's, from Begin to the end of the pass
    Input* current{};
    TargetSet targets;
    SamplerSet samplers_depth{}, samplers_colour{};
    std::unique_ptr<VStream::Job> ready;
    bool comparing{};
    u32 off_frames{}; ///< with ours off: one in four is timed
    PassTimer::Ticket game_time;

    PassTimer timer;
    std::array<Meter, TimedCount> gpu;
    Meter publish{.task = 11}, plan{.task = 12}, wait{.task = 16}, begin{.task = 15}, prepare{.task = 17}, encode{.task = 18}, rings;
    Meter take{.task = 13}, settle{.task = 14}, complete, again, verdict;
    Moved moved_between; ///< (m) between the early reading and a second one at the gate
    u64 read_twice{};
    std::atomic<u64> native_exits{0}, exit_refusals{0};
    std::atomic<u64> taken{0}, objects_left{0}, objects_prepared{0}, completed_refused{0}, completed_for_check{0}, lost_frames{0}, unshifted{0}, dropped{0};
    std::array<Meter, static_cast<std::size_t>(Part::Count)> scene; ///< the game's own work on the view
    PlanTimes plan_parts;
    Meter begin_targets, begin_samplers, begin_findable, begin_images, begin_blocks;
    std::atomic<u64> published{0}, no_place{0}, drawn{0}, left_to_game{0}, lost_buffers{0}, left_out{0}, programs_kept{0}, not_comparable{0};
    std::atomic<u64> edits_bodies{0}, edits_models{0}, edits_surfaces{0}, edits_clusters{0}, edits_resources{0}, edits_removed{0}, edits_resets{0}, bodies{0}, seen{0}, draws{0}, elsewhere{0};

    // comparisons
    std::mutex judge_m;
    std::atomic<u64> compared{0}, equal{0}, texels{0}, ties{0}, newer{0}, both{0}, unexplained{0}, frames_unexplained{0}, controls{0}, controls_seen{0};
    json last = json::array();
};
OwnState& S() {
    static auto* s = new OwnState; // (threads of the port outlive static storage)
    return *s;
}
void PollTimes(OwnState& s) {
    s.timer.Poll([&](u32 kind, std::span<const u64> ns) { if (kind < s.gpu.size() && !ns.empty()) s.gpu[kind].Add(ns[0]); });
}
void Refuse(const std::string& why) {
    OwnState& s = S();
    const std::scoped_lock lock{s.m};
    ++s.refused[why];
}
json Report();
bool ReadHere(Input& in);
void Learn(const Input& in);
void PlannerThread();
void JudgeThread();
/// Once there is a device
bool Open() {
    OwnState& s = S();
    if (!Core::Vkb::Device::Ready()) return false;
    std::call_once(s.opened, [&] {
        const VkbVulkan::Instance& d = Core::Vkb::Device::Instance();
        s.programs.Open(d.GetDevice(), d.IsSubgroupSize64Supported());
        s.alignment = std::max<u64>(d.StorageMinAlignment(), 64);
        s.timer.Make(d.GetDevice(), d.GetAllocator(), d.GetPhysicalDevice().getProperties().limits.timestampPeriod);
        s.device_ready = true;
        Core::DebugServer::Register("/gbuffer_own", "the geometry scene's own G-buffer (TLG_GBUFFER_OWN): frames drawn and compared, refusals by reason, times; ?shot=<path>: the next presented picture", [](const auto& params) {
            if (const auto it = params.find("shot"); it != params.end()) TlgCapture::RequestScreenshotTo(it->second);
            return Report().dump(2);
        });
        std::thread{PlannerThread}.detach();
        std::thread{JudgeThread}.detach();
    });
    return s.device_ready;
}

void PlannerThread() {
    Common::SetCurrentThreadName("vkb:GeometryPlan");
    OwnState& s = S();
    for (;;) {
        Input* in = nullptr;
        u32 width = 0, height = 0;
        {
            std::unique_lock lock{s.m};
            s.wanted.wait(lock, [&] { return !s.to_plan.empty() || s.extra_plan; });
            if (s.to_plan.empty()) {
                auto work=std::exchange(s.extra_plan,{});
                lock.unlock();
                work();
                continue;
            }
            in = s.to_plan.front(), s.to_plan.pop_front(), width = s.width, height = s.height;
        }
        if (in->state == Input::State::Reading && !ReadHere(*in)) continue; // (its state is this thread's until it is Pending)
        const auto t = Clock::now();
        auto plan = std::make_shared<Planned>();
        const auto shelf = s.programs.Now();
        const std::string why = width == 0 ? "no pass has shown its targets yet" : (in->faults & fault::Refuse) != 0 ? "a fault was asked for" : MakePlan(in->facts, s.mirror, *shelf, width, height, in->compare ? &in->engine_order : nullptr, in->faults, *plan, &s.plan_parts, ForwardMode()!=0);
        s.plan.Add(Since(t));
        if (why.empty() && (Core::TestDelay::TriangleRuns() & 1) != 0) { // (only the view's triangles: runs.h)
            const auto cut = Clock::now();
            s.cut_runs.Step([](u64 address, void* to, std::size_t bytes) { return Guarded([&] { std::memcpy(to, reinterpret_cast<const void*>(address), bytes); }); });
            float boy[3], radius = 0;
            const bool near_only = Core::TestDelay::NearBoy(boy, radius);
            CullRuns(s.mirror.Get(), in->facts.camera, plan->ours, s.cut_runs, plan->visible, near_only ? boy : nullptr, radius);
            s.runs_choice.Add(Since(cut));
            const auto n = s.cut_runs.Count();
            for (const auto& v : plan->visible) s.runs_triangles += v.triangles, s.runs_kept += v.kept, s.runs_unknown += v.unknown, s.runs_ranges += v.ranges.size();
            s.runs_meshes = n.meshes, s.runs_ready = n.ready, s.runs_refused = n.refused, s.runs_changed = n.changed, ++s.runs_frames;
        }
        if (why.empty()) {
            const auto& e = plan->edits;
            s.edits_bodies += e.bodies, s.edits_models += e.models, s.edits_surfaces += e.surfaces, s.edits_clusters += e.clusters, s.edits_resources += e.resources, s.edits_removed += e.removed, s.edits_resets += e.resets;
            if (!in->owned && !in->states.empty()) Learn(*in); // (an owned frame holds nothing but what is known)
            s.bodies += plan->bodies, s.seen += plan->seen, s.draws += plan->draws, s.elsewhere += plan->elsewhere;
        }
        {
            const std::scoped_lock lock{s.m};
            in->why = why, in->plan = why.empty() ? std::move(plan) : nullptr, in->state = Input::State::Planned;
        }
        s.planned.notify_all();
    }
}

/// The frame's facts, read here: the heads at once, the rest when the gate opens. The scene thread lets go of the scene only when this is done (Settle). False: no frame
bool ReadHere(Input& in) {
    OwnState& s = S();
    std::optional<Refusal> bad;
    std::string why;
    u32 seen = 0;
    auto t = Clock::now();
    auto bodies = [&] { ReadBodies(in.facts, &in.states); };
    if (!Guarded([&] { bad = ReadFirst(in.scene, in.cull_view, in.facts, seen); })) why = "the frame cannot be read";
    else if (bad) why = "the frame's facts: " + bad->detail;
    // a frame that was asked for holds known bodies only, of which the engine makes nothing new: read on. Otherwise its batches come first
    const bool early = in.asked;
    if (early && why.empty() && !Guarded(bodies)) why = "the frame cannot be read";
    u64 spent = Since(t);
    in.gate.wait(Input::Closed, std::memory_order_acquire);
    t = Clock::now();
    if (why.empty() && in.gate.load(std::memory_order_acquire) != Input::Open) why = "the view was not drawn";
    if (!early && why.empty() && !Guarded(bodies)) why = "the frame cannot be read";
    if (why.empty() && !Guarded([&] {
            ReadView(in.frame_view, in.facts);
            if (in.compare) in.engine_order = ShadowLive::ReadEngineSelection(in.cull_view);
        })) {
        why = "the frame cannot be read";
    }
    in.facts.sorted_variants.clear();
    if (why.empty() && ForwardColourOn() && !Guarded([&]{forward_scene::Publish(in.facts);}))
        in.facts.sorted_variants.clear();
    in.facts.leading=why.empty() && LeadingOn();
    if(in.facts.leading && !Guarded([&]{forward_scene::PublishLeading(in.facts);}))
        in.facts.leading=false;
    s.publish.Add(spent + Since(t));
    if (early && in.twice && why.empty()) { // (tests: the same once more, now that the scene thread is through with the view)
        auto again = std::make_unique<Facts>();
        std::vector<ShadowLive::Signature> states;
        u32 n = 0;
        if (Guarded([&] { (void)ReadFirst(in.scene, in.cull_view, *again, n), ReadBodies(*again, &states); })) {
            const Moved m = Compare(in.facts, *again);
            const std::scoped_lock lock{s.m};
            Moved& all = s.moved_between;
            ++s.read_twice, all.heads += m.heads + (states != in.states), all.sections += m.sections, all.worlds += m.worlds, all.poses += m.poses, all.programs += m.programs, all.models += m.models, all.surfaces += m.surfaces, all.constants += m.constants;
        }
    }
    if (why.empty() && in.foreign) why = "another list's batches are in ours";
    t = Clock::now();
    std::string no = why;
    if (in.asked && no.empty()) { // may the game let go of it? Only when nothing can refuse the plan any more: everything seen was planned in this very shape
        if ((in.faults & fault::Refuse) != 0) no = "a fault was asked for";
        else if (in.facts.list_owner && *in.facts.list_owner > 1) no = "a view whose batches are not split by surface";
        else if (!MakeViewBlock(in.facts.camera)) no = "a camera of a kind whose constants are not known";
        else if (seen != in.listed) no = "ours sees other bodies than the game";
        else if (NativeExit()) {
            in.exit=ResolveExit(in.facts,in.order,in.left,in.shared,in.secondary);
            if (!in.exit) { no="unresolved geometry exit"; ++s.exit_refusals; }
        }
        const std::scoped_lock lock{s.known_m};
        if (no.empty()) for (const BodyFact& b : in.facts.bodies) {
            if (!b.object.detailed) continue;
            const auto it = s.known.find(b.object.id);
            if (it == s.known.end() || it->second.shape != StandingOf(b, in.facts).shape) { no = it == s.known.end() ? "a body nobody planned" : "a body in another shape than it was planned in"; break; }
        }
        s.verdict.Add(Since(t));
    }
    {
        const std::scoped_lock lock{s.m};
        in.owned = in.bypassed = in.asked && no.empty(), in.read = true, in.why = why;
        if (in.asked && !no.empty()) ++s.completed[no];
        in.state = why.empty() ? Input::State::Pending : Input::State::Planned;
        s.published += why.empty();
    }
    s.planned.notify_all();
    return why.empty();
}
/// The bodies of a plan that held
void Learn(const Input& in) {
    OwnState& s = S();
    const std::scoped_lock lock{s.known_m};
    if (s.known.size() > 16384) s.known.clear();
    std::size_t n = 0;
    for (const BodyFact& b : in.facts.bodies) {
        if (!b.object.detailed || n >= in.states.size()) continue;
        const Standing is = StandingOf(b, in.facts);
        s.known[b.object.id] = {in.states[n++], !is.ours, is.shape};
    }
}

// ----- resolving
/// How many are not there: their draws are left out
u32 FindImages(const Planned& p, Bound& b) {
    u32 missing = 0;
    for (const auto& [k, view] : p.used.images) {
        ImageBinding i{.layout = vk::ImageLayout::eGeneral};
        if (!Core::Vkb::ViewForCompute(view, vk::ImageViewType::e2D, vk::CommandBuffer{}, i.view, &i.image)) i = {}, ++missing;
        b.images.push_back(i);
    }
    return missing;
}
/// Where the job is resolved
u32 FindBuffers(const Planned& p, u64 alignment, const std::set<Key>& streams, Bound& b) {
    u32 missing = 0;
    b.buffers.clear();
    for (const auto& [k, at] : p.used.buffers) {
        Core::Vkb::BufferWindow w;
        const bool there = Core::Vkb::FindBuffer(at.address, at.bytes, w) && w.buffer && (!streams.contains(k) || w.offset % alignment == 0);
        b.buffers.push_back(there ? BufferBinding{w.buffer, w.offset, at.bytes} : BufferBinding{}), missing += !there;
    }
    return missing;
}
Bindings BindingsOf(const Planned& p, const Bound& b, u32 pass, const Pass& described, const Blocks& blocks, std::span<const ImageBinding> targets) {
    return {.buffer = [&](const Key& k) -> std::optional<BufferBinding> {
                const u32 i = p.used.Place(k);
                return i < b.buffers.size() && b.buffers[i].buffer ? std::optional{b.buffers[i]} : std::nullopt;
            },
            .block = [&](u32 i) { return BufferBinding{blocks.allocation->Handle(), blocks.at[i], described.blocks[i].bytes}; },
            .image = [&, targets](const Key& k) -> std::optional<ImageBinding> {
                if (k == p.targets.depth) return targets[DepthTarget];
                for (u32 t = 0; t < Colours; ++t) if (k == p.targets.colour[t]) return targets[t];
                const u32 i = p.used.Place(k);
                return i != ~0u && i >= b.buffers.size() && i - b.buffers.size() < b.images.size() && b.images[i - b.buffers.size()].view ? std::optional{b.images[i - b.buffers.size()]} : std::nullopt;
            },
            .sampler = [&, pass](u32 n) { return n < 16 ? b.samplers[pass][n] : vk::Sampler{}; }};
}
std::vector<VStream::Use> ReadsOf(const Bound& b) {
    std::vector<VStream::Use> uses;
    for (const BufferBinding& x : b.buffers) if (x.buffer) uses.push_back(VStream::BufferUse(x.buffer, x.offset, x.bytes, false));
    for (const ImageBinding& x : b.images) if (x.image) uses.push_back(VStream::ImageUse(x.image, false));
    return uses;
}

/// Ours in the game's targets
struct DrawJob final : Core::Vkb::CoordTrace::DrawConsumer {
    void ReadBuffers(VStream::UseSink& sink) const override {
        for (const auto& x : bound.buffers)
            if (x.buffer) sink.Add(VStream::BufferUse(x.buffer,x.offset,x.bytes,false));
    }
    std::shared_ptr<Planned> plan;
    Bound bound;
    std::array<ImageBinding, TargetCount> targets;
    PairBlocks blocks;
    u64 alignment{};
    std::array<PassTimer::Ticket, 2> time;
    std::array<float, 2> shift{}; ///< taken on the render thread (Aa::PassJitter)
    bool prepared{};

    [[nodiscard]] u8 PassKind() const override { return 1; }
    void Prepare() override {
        const auto t = Clock::now();
        prepared = true;
        const auto missing = FindBuffers(*plan, alignment, plan->streams, bound);
        S().lost_buffers += missing;
        resolved = !missing && plan->ours[0].schedule && plan->ours[1].schedule;
        if (Core::Vkb::CoordTrace::CameraRecord() && missing) no_prerecord = true;
        if (Core::Vkb::CoordTrace::Inputs::Watching(coord_id)) {
            namespace CT = Core::Vkb::CoordTrace;
            for (const Key& k : plan->history) {
                const auto i = plan->used.Place(k);
                if (i >= bound.buffers.size() || !bound.buffers[i].buffer) continue;
                const auto& x = bound.buffers[i];
                CT::Inputs::Note(CT::PriorPose,coord_id,VStream::BufferUse(x.buffer,x.offset,x.bytes,false));
            }
            Core::Vkb::CoordTrace::Inputs inputs{coord_id};
            for (const auto& x : bound.buffers)
                if (x.buffer) inputs.Add(VStream::BufferUse(x.buffer, x.offset, x.bytes, false));
            for (const auto& x : bound.images)
                if (x.image) inputs.Add(VStream::ImageUse(x.image, false));
            if (plan->ours[0].schedule || plan->ours[1].schedule)
                inputs.Add(VStream::ImageUse(targets[DepthTarget].image, true));
            if (plan->ours[1].schedule)
                for (u32 c = 0; c < Colours; ++c) inputs.Add(VStream::ImageUse(targets[c].image, true));
            inputs.Finish(2, !missing);
        }
        S().prepare.Add(Since(t));
    }
    void Run(vk::CommandBuffer cmd) override {
        if (!prepared) Prepare();
        const auto t = Clock::now();
        OwnState& s = S();
        for (const auto& b : blocks) VStream::KeepForCommand(b.allocation);
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Native, Core::Vkb::CoordTrace::Current(), 2);
        VStream::BreakPass(cmd);
        VStream::CostStamp(cmd, Costs::Native, Costs::PartBefore);
        for (u32 n = 0; n < 2; ++n) {
            const auto part = n == 0 ? Costs::GeometryDepth : Costs::GeometryColour;
            const Drawn& d = plan->ours[n];
            if (d.schedule != nullptr) {
                auto uses = ReadsOf(bound);
                uses.push_back(VStream::ImageUse(targets[DepthTarget].image, true));
                if (n == 1) for (u32 c = 0; c < Colours; ++c) uses.push_back(VStream::ImageUse(targets[c].image, true));
                (void)VStream::Hazard(cmd, uses, VStream::Agent::Graphics);
            }
            s.timer.Start(cmd, time[n]);
            if (d.schedule != nullptr) {
                auto names = BindingsOf(*plan, bound, n, d.schedule->pass, blocks[n], targets);
                names.shift = shift;
                if (plan->visible[n].Draws() != 0) names.visible = &plan->visible[n];
                if (VStream::Costing() > 1) names.behind_draw = [part](vk::CommandBuffer c, u64 program, u32 indices) { VStream::CostStamp(c, Costs::Native, part, program, indices); };
                s.left_out += s.programs.Backend().Encode(cmd, d.commands, names);
            }
            VStream::CostStamp(cmd, Costs::Native, part);
            s.timer.Mark(cmd, time[n], 1), s.timer.Finish(cmd, time[n], 2);
            VStream::CostStamp(cmd, Costs::Native, Costs::GeometryTimer);
        }
        Core::Vkb::Graphics::ForgetDrawState(); // (the next draw of this recording sends its pipeline, state and set again)
        s.encode.Add(Since(t));
    }
};

// ----- comparing
void Everything(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 all{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost,
                                 .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eHostRead};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &all});
}
constexpr auto Both = vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil;
vk::ImageAspectFlags AspectOf(u32 target) { return target == DepthTarget ? Both : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eColor}; }
/// A set of targets of our own, of the game's formats. It lives as long as the process
struct Copies {
    std::array<ImageBinding, TargetCount> at{};
    std::array<vk::Format, TargetCount> format{};
    bool laid_out{};
    const char* Make(const TargetSet& like) {
        if (at[0].image) {
            for (u32 t = 0; t < TargetCount; ++t) if (format[t] != like.image[t].format) return "the targets changed their format";
            return width == like.width && height == like.height ? nullptr : "the targets changed their size";
        }
        const VkbVulkan::Instance& d = Core::Vkb::Device::Instance();
        width = like.width, height = like.height;
        for (u32 t = 0; t < TargetCount; ++t) {
            const bool depth = t == DepthTarget;
            const vk::ImageCreateInfo ci{.imageType = vk::ImageType::e2D, .format = format[t] = like.image[t].format, .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
                                         .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst | (depth ? vk::ImageUsageFlagBits::eDepthStencilAttachment : vk::ImageUsageFlagBits::eColorAttachment)};
            VmaAllocationCreateInfo on_device{};
            on_device.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            VkImage image{};
            VmaAllocation memory{};
            if (vmaCreateImage(d.GetAllocator(), reinterpret_cast<const VkImageCreateInfo*>(&ci), &on_device, &image, &memory, nullptr) != VK_SUCCESS) return "no memory for our own targets";
            const auto [r, view] = d.GetDevice().createImageView({.image = vk::Image{image}, .viewType = vk::ImageViewType::e2D, .format = format[t], .subresourceRange = {AspectOf(t), 0, 1, 0, 1}});
            if (r != vk::Result::eSuccess) return "a view of our own targets";
            at[t] = {vk::Image{image}, view, vk::ImageLayout::eGeneral};
        }
        return nullptr;
    }
    /// The recording thread, before any use
    void LayOut(vk::CommandBuffer cmd) {
        if (std::exchange(laid_out, true)) return;
        std::array<vk::ImageMemoryBarrier2, TargetCount> b;
        for (u32 t = 0; t < TargetCount; ++t) b[t] = {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                                                      .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = at[t].image,
                                                      .subresourceRange = {AspectOf(t), 0, 1, 0, 1}};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(b.size()), .pImageMemoryBarriers = b.data()});
    }

private:
    u32 width{}, height{};
};
struct CompareTargets { Copies cleared, work; };
CompareTargets& CT() {
    static auto* c = new CompareTargets;
    return *c;
}
void CopyImage(vk::CommandBuffer cmd, vk::Image from, const vk::ImageSubresourceRange& range, vk::Image to, u32 target, u32 width, u32 height) {
    const vk::ImageCopy c{.srcSubresource = {AspectOf(target), range.baseMipLevel, range.baseArrayLayer, 1}, .dstSubresource = {AspectOf(target), 0, 0, 1}, .extent = {width, height, 1}};
    cmd.copyImage(from, vk::ImageLayout::eGeneral, to, vk::ImageLayout::eGeneral, c);
}
/// The game's targets as they are at this place of the stream -> where every picture of ours starts
struct StartJob final : VStream::Job {
    TargetSet from;
    bool depth{};
    void Run(vk::CommandBuffer cmd) override {
        Copies& to = CT().cleared;
        VStream::BreakPass(cmd);
        std::vector<VStream::Use> uses;
        for (u32 t = 0; t < TargetCount; ++t) if ((t == DepthTarget) == depth) uses.push_back(VStream::ImageUse(from.image[t].image, false));
        (void)VStream::Hazard(cmd, uses, VStream::Agent::Transfer);
        to.LayOut(cmd), Everything(cmd);
        for (u32 t = 0; t < TargetCount; ++t) if ((t == DepthTarget) == depth) CopyImage(cmd, from.image[t].image, from.image[t].range, to.at[t].image, t, from.width, from.height);
        Everything(cmd);
    }
};
constexpr u32 Pictures = 6; ///< the game's; ours as it is; its ties; its later materials; both; (dumped frames) the cleared targets all of ours start from
struct Flight {
    std::shared_ptr<Planned> plan;
    json line;
    HostBuffer host;
    u32 width{}, height{}, faults{};
    u64 stride{};
    std::array<bool, Pictures> there{};
    std::array<u32, 2> newer{};
    std::atomic<u64> value{0}; ///< the stream's value that has it
    bool keep{};               ///< its pictures are written to TLG_GBUFFER_DUMP
    [[nodiscard]] std::array<u64, Colours + 2> Offsets(u32 picture) const {
        std::array<u64, Colours + 2> o;
        const u64 n = u64{width} * height, part = (n * 4 + 63) & ~u64{63};
        for (u32 i = 0; i < o.size(); ++i) o[i] = picture * stride + i * part;
        return o;
    }
    static u64 StrideFor(u32 w, u32 h) { return (Colours + 2) * ((u64{w} * h * 4 + 63) & ~u64{63}); }
    [[nodiscard]] Picture At(u32 picture) const {
        const auto o = Offsets(picture);
        Picture p;
        for (u32 i = 0; i < Colours; ++i) p.colour[i] = host.As<u8>() + o[i];
        return p.depth = host.As<u8>() + o[Colours], p.stencil = host.As<u8>() + o[Colours + 1], p;
    }
};
std::mutex g_flights_m;
std::vector<std::shared_ptr<Flight>> g_flights; ///< (g_flights_m)
struct CompareJob final : VStream::Job {
    std::shared_ptr<Flight> f;
    Bound bound;
    TargetSet game;
    std::array<PairBlocks, 4> blocks; ///< per picture of ours
    u64 alignment{};
    bool prepared{};
    /// In stream order, so behind the game's pass: whatever version of a material its draws took, it is published by now
    void Prepare() override {
        prepared = true;
        S().lost_buffers += FindBuffers(*f->plan, alignment, f->plan->streams, bound);
        std::map<u64, SurfaceFact> now;
        (void)Guarded([&] { for (const auto& m : f->plan->materials[0]) if (!now.contains(m.surface)) now[m.surface] = ReadSurfaceNow(m.surface); });
        for (const u32 which : {0u, 1u}) {
            if (which == 1 && !f->plan->ties) break;
            const auto newer = NewerMaterials(*f->plan, which, now);
            for (const Newer& n : newer) blocks[2 + which][n.pass].Write(n.block, n.bytes);
            f->newer[which] = static_cast<u32>(newer.size()), f->there[3 + which] = !newer.empty();
        }
    }
    void Copy(vk::CommandBuffer cmd, u32 picture, u32 target, vk::Image image, const vk::ImageSubresourceRange& range) const {
        const auto o = f->Offsets(picture);
        const auto part = [&](vk::ImageAspectFlags aspect, u64 at) {
            const vk::BufferImageCopy c{.bufferOffset = at, .imageSubresource = {aspect, range.baseMipLevel, range.baseArrayLayer, 1}, .imageExtent = {f->width, f->height, 1}};
            cmd.copyImageToBuffer(image, vk::ImageLayout::eGeneral, f->host.Handle(), c);
        };
        if (target != DepthTarget) return part(vk::ImageAspectFlagBits::eColor, o[target]);
        part(vk::ImageAspectFlagBits::eDepth, o[Colours]), part(vk::ImageAspectFlagBits::eStencil, o[Colours + 1]);
    }
    void Run(vk::CommandBuffer cmd) override {
        if (!prepared) Prepare();
        OwnState& s = S();
        for (const auto& pair : blocks) for (const auto& b : pair) VStream::KeepForCommand(b.allocation);
        const Planned& p = *f->plan;
        Copies &from = CT().cleared, &work = CT().work;
        VStream::BreakPass(cmd);
        (void)VStream::Hazard(cmd, ReadsOf(bound), VStream::Agent::Graphics);
        std::vector<VStream::Use> uses;
        for (const auto& i : game.image) uses.push_back(VStream::ImageUse(i.image, false));
        (void)VStream::Hazard(cmd, uses, VStream::Agent::Transfer);
        work.LayOut(cmd), Everything(cmd);
        for (u32 t = 0; t < TargetCount; ++t) Copy(cmd, 0, t, game.image[t].image, game.image[t].range);
        for (u32 v = 0; v < 4; ++v) {
            if (!f->there[1 + v]) continue;
            const Pair& pair = (v & 1) == 0 ? p.ours : *p.ties;
            for (u32 t = 0; t < TargetCount; ++t) CopyImage(cmd, from.at[t].image, {AspectOf(t), 0, 1, 0, 1}, work.at[t].image, t, f->width, f->height);
            Everything(cmd);
            for (u32 n = 0; n < 2; ++n) {
                if (pair[n].schedule == nullptr) continue;
                s.left_out += s.programs.Backend().Encode(cmd, pair[n].commands, BindingsOf(p, bound, n, pair[n].schedule->pass, blocks[v][n], work.at));
                Everything(cmd);
            }
            for (u32 t = 0; t < TargetCount; ++t) Copy(cmd, 1 + v, t, work.at[t].image, {AspectOf(t), 0, 1, 0, 1});
            Everything(cmd);
        }
        if (f->there[5]) for (u32 t = 0; t < TargetCount; ++t) Copy(cmd, 5, t, from.at[t].image, {AspectOf(t), 0, 1, 0, 1});
        Everything(cmd);
        Core::Vkb::Graphics::ForgetDrawState();
        f->value.store(VStream::RecordingValue(), std::memory_order_release);
    }
};
void JudgeOne(const Flight& f) {
    OwnState& s = S();
    if (f.keep) {
        std::ofstream to{std::string{std::getenv("TLG_GBUFFER_DUMP")} + "/" + std::to_string(f.line["frame"].get<u64>()) + ".raw", std::ios::binary}; // (five pictures, each part as in Offsets)
        to.write(f.host.As<char>(), static_cast<std::streamsize>(Pictures * f.stride));
    }
    std::vector<Picture> causes;
    std::vector<u32> which;
    for (u32 v = 2; v < 5; ++v) if (f.there[v]) causes.push_back(f.At(v)), which.push_back(v);
    const Comparison c = Judge(f.At(0), f.At(1), causes, f.width, f.height);
    static constexpr const char* names[] = {"", "", "ties", "later_materials", "both"};
    json line = f.line, explained = json::object(), where = json::array();
    for (std::size_t i = 0; i < which.size(); ++i) explained[names[which[i]]] = c.explained[i];
    for (const auto& w : c.where) where.push_back({w.x, w.y, w.targets, w.first[0], w.first[1]});
    line["raw"] = {{"texels", c.raw}, {"of", c.texels}, {"by_target", c.by_target}};
    line["explained"] = explained, line["later_blocks"] = f.newer, line["unexplained"] = c.unexplained;
    if (c.unexplained != 0) line["where"] = where, line["box"] = c.box;
    const bool control = f.faults != 0;
    const std::scoped_lock lock{s.judge_m};
    if (control) {
        line["control"] = f.faults, ++s.controls, s.controls_seen += c.unexplained != 0;
    } else {
        ++s.compared, s.equal += c.raw == 0, s.texels += c.raw, s.unexplained += c.unexplained, s.frames_unexplained += c.unexplained != 0;
        for (std::size_t i = 0; i < which.size(); ++i) (which[i] == 2 ? s.ties : which[i] == 3 ? s.newer : s.both) += c.explained[i];
    }
    if (!s.log.empty()) std::ofstream{s.log, std::ios::app} << line.dump() << "\n";
    s.last.push_back(std::move(line));
    if (s.last.size() > 8) s.last.erase(s.last.begin());
}
void JudgeThread() {
    Common::SetCurrentThreadName("vkb:GeometryJudge");
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        std::vector<std::shared_ptr<Flight>> done;
        {
            const std::scoped_lock lock{g_flights_m};
            std::erase_if(g_flights, [&](const auto& f) {
                const u64 v = f->value.load(std::memory_order_acquire);
                return v != 0 && v <= VStream::CompletedValue() ? (done.push_back(f), true) : false;
            });
        }
        for (const auto& f : done) JudgeOne(*f);
    }
}

// ----- the render thread's part
std::string FindTargets(u64 rd, TargetSet& out) {
    const bool read = Guarded([&] {
        using NativeGuest::R;
        const u64 ctx = R<u64>(rd + 0x2d8);
        const auto id = [](u64 object) { return object != 0 ? R<u64>(object + 0x10) : 0; };
        for (u32 t = 0; t < Colours; ++t) out.view[t] = t < R<u32>(ctx + 0x4484) ? id(R<u64>(ctx + 0x4488 + 8ull * t)) : 0;
        out.view[DepthTarget] = id(R<u64>(ctx + 0x44d0));
    });
    if (!read) return "the targets cannot be read";
    for (u32 t = 0; t < TargetCount; ++t) {
        auto& i = out.image[t];
        if (out.view[t] == 0 || !Core::Vkb::ViewImageFor(out.view[t], i)) return "a target is not there";
        if (i.samples != 1 || i.is_depth != (t == DepthTarget) || (t == DepthTarget && i.format != vk::Format::eD32SfloatS8Uint)) return "a target of another kind";
        if (t == 0) out.width = i.width, out.height = i.height;
        else if (i.width != out.width || i.height != out.height) return "targets of different sizes";
    }
    return {};
}
std::string FindSamplers(u64 rd, SamplerSet& depth, SamplerSet& colour) {
    const auto all = [&](SamplerSet& to, u32 outputs) {
        std::array<u64, 16> objects{};
        if (!Guarded([&] { objects = ReadSamplers(rd); })) return false;
        const auto look = Core::Vkb::Aa::LookFor(outputs);
        for (u32 i = 0; i < 16; ++i) if (objects[i] != 0 && !Guarded([&] { to[i] = Core::Vkb::SamplerFor(objects[i], false, look.bias_q, look.aniso); })) return false;
        return true;
    };
    return all(depth, 0) && all(colour, (1u << Colours) - 1) ? "" : "the samplers cannot be made";
}
/// The clusters as the pass finds them now
std::string StepRings(Planned& p) {
    std::vector<RingNow> now;
    bool same = false;
    if (!Guarded([&] { same = ReadRings(p.clusters, now); })) return "the clusters cannot be read";
    if (!same) return "a cluster changed behind the plan";
    for (const RingNow& r : now) {
        const auto k = p.rings.find(r.cluster);
        if (k == p.rings.end()) continue;
        for (const auto& [key, at] : {std::pair{k->second.records, r.records}, std::pair{k->second.previous, r.previous}})
            if (const u32 i = p.used.Place(key); key.valid() && i < p.used.buffers.size()) p.used.buffers[i].second = at;
    }
    return {};
}
std::string Findable(const Planned& p) {
    std::vector<Core::Vkb::ContentAsk> asks;
    for (const auto& [k, b] : p.used.buffers) asks.push_back({.address = b.address, .size = b.bytes});
    for (const auto& [k, v] : p.used.images) asks.push_back({.view = v});
    std::vector<Core::Vkb::ContentFacts> facts(asks.size());
    Core::Vkb::PeekContents(asks, facts);
    for (std::size_t i = 0; i < facts.size(); ++i) if (!facts[i].there) return i < p.used.buffers.size() ? "a buffer is not there" : "a texture is not there";
    return {};
}
/// A job of the pass. It takes its game queue where it is made, not where it is enqueued: one without a queue goes to the device at the next cut, ahead of the
/// frame's held work (the first live comparisons saw the frame before that way)
template <class J>
std::unique_ptr<J> MakeJob(VStream::Work work) {
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    auto job = std::make_unique<J>();
    job->work = work;
    return job;
}
void Defer(std::function<void(vk::CommandBuffer)> fn) {
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    VStream::Defer(VStream::Work::Other, std::move(fn));
}
void StartGameTime(Timed kind) {
    OwnState& s = S();
    s.game_time = s.timer.Take(kind);
    if (s.game_time) Defer([t = s.game_time](vk::CommandBuffer cmd) { VStream::OwnMemoryOnly(), VStream::BreakPass(cmd), S().timer.Start(cmd, t); });
}
void StopGameTime() {
    OwnState& s = S();
    if (!s.game_time) return;
    Core::Vkb::Graphics::FlushBatch(); // (the pass's last draws)
    Defer([t = std::exchange(s.game_time, {})](vk::CommandBuffer cmd) { VStream::OwnMemoryOnly(), VStream::BreakPass(cmd), S().timer.Mark(cmd, t, 1), S().timer.Finish(cmd, t, 2); });
}
void Release() {
    OwnState& s = S();
    if (s.current == nullptr) return;
    const std::scoped_lock lock{s.m};
    if (s.current != &s.extra.input) { // (kept for the tick's extra frames: the game has not prepared what ours drew)
        s.extra.have = Core::TestDelay::ExtraFrames() != 0 && s.current->owned && s.current->why.empty();
        if (s.extra.have) std::swap(s.extra.input.facts, s.current->facts), s.extra.input.exit = std::move(s.current->exit), s.extra.input.frame_view = s.current->frame_view;
    }
    s.current->state = Input::State::Free, s.current->plan = nullptr, s.current = nullptr;
}
/// `whatever`: nobody else can draw the frame, so what is not there is left out and counted
std::string MakeDrawJob(const std::shared_ptr<Planned>& plan, bool whatever) {
    OwnState& s = S();
    auto job = MakeJob<DrawJob>(VStream::Work::Draw);
    job->native = 2;
    for (u32 t = 0; t < TargetCount; ++t) {
        Core::Vkb::Attachment a;
        if (!Core::Vkb::AttachmentFor(s.targets.view[t], s.targets.image[t].format, {}, a) || !a.view) return "a target cannot be drawn into";
        job->targets[t] = {a.image, a.view, vk::ImageLayout::eGeneral};
    }
    auto t = Clock::now();
    if (std::string why = whatever ? "" : Findable(*plan); !why.empty()) return why;
    s.begin_findable.Add(Since(t)), t = Clock::now();
    if (const u32 missing = FindImages(*plan, job->bound); missing != 0) {
        if (!whatever) return "a texture is not there";
        s.lost_buffers += missing;
    }
    s.begin_images.Add(Since(t)), t = Clock::now();
    job->bound.samplers = {s.samplers_depth, s.samplers_colour};
    job->shift = Core::Vkb::Aa::PassJitter(s.targets.image[DepthTarget].texture_id);
    for (u32 n = 0; n < 2; ++n) if (plan->ours[n].schedule != nullptr &&
        !job->blocks[n].Put(plan->ours[n].schedule->pass, s.alignment)) return "no memory for geometry constants";
    s.begin_blocks.Add(Since(t));
    job->plan = plan, job->alignment = s.alignment, job->weight = std::max(plan->draws, 1u);
    PollTimes(s); // (every frame: with the places full, frames were drawn that the GPU's count never showed, 8 of 50 in launch two3)
    job->time = {s.timer.Take(OurDepth), s.timer.Take(OurColour)};
    s.ready = std::move(job);
    return {};
}
json Numbers(const Camera& c) {
    const auto distance = [](const Vec4& a, const Vec4& b) { return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2])); };
    const float turn = -(c.forward[0] * c.previous_back[0] + c.forward[1] * c.previous_back[1] + c.forward[2] * c.previous_back[2]);
    return {{"eye", {c.eye[0], c.eye[1], c.eye[2]}}, {"forward", {c.forward[0], c.forward[1], c.forward[2]}}, {"moved", distance(c.eye, c.previous_eye)}, {"turned_degrees", std::acos(std::clamp(std::fabs(turn), 0.f, 1.f)) * 57.29578f}};
}
std::string MakeCompareJob(const Input& in) {
    OwnState& s = S();
    const std::shared_ptr<Planned>& plan = in.plan;
    auto f = std::make_shared<Flight>();
    auto job = MakeJob<CompareJob>(VStream::Work::Other);
    f->plan = plan, f->width = s.targets.width, f->height = s.targets.height, f->stride = Flight::StrideFor(f->width, f->height), f->faults = in.faults & ~(fault::Refuse | fault::Late);
    f->there = {true, true, plan->ties.has_value(), false, false};
    if (FindImages(*plan, job->bound) != 0) return "a texture is not there";
    if (!f->host.Make(Core::Vkb::Device::Instance().GetAllocator(), Pictures * f->stride, HostBuffer::For::Reading)) return "no memory for the copies";
    job->bound.samplers = {s.samplers_depth, s.samplers_colour};
    for (u32 v = 0; v < 4; ++v) {
        const Pair* pair = (v & 1) == 0 ? &plan->ours : plan->ties ? &*plan->ties : nullptr;
        if (pair != nullptr) for (u32 n = 0; n < 2; ++n) if ((*pair)[n].schedule != nullptr &&
            !job->blocks[v][n].Put((*pair)[n].schedule->pass, s.alignment)) return "no memory for comparison constants";
    }
    f->line = {{"frame", in.facts.frame}, {"bypassed", in.bypassed}, {"bodies", plan->bodies}, {"seen", plan->seen}, {"draws", plan->draws}, {"camera", Numbers(in.facts.camera)}, {"moved_among_equals", plan->moved}, {"only_among_equals", plan->only_ties},
               {"edited", {plan->edits.bodies, plan->edits.models, plan->edits.surfaces, plan->edits.clusters, plan->edits.resources, plan->edits.removed}}};
    {   // the same facts as they are behind the pass: anything that is no longer what the plan was made from is named
        Facts now;
        (void)Guarded([&] { ReadCameraNow(in.frame_view, now.camera); });
        json changed = json::object();
        const auto look = [&](const char* name, const auto& a, const auto& b) { if (!std::equal(a.begin(), a.end(), b.begin())) changed[name] = {a, b}; };
        const Camera &a = in.facts.camera, &b = now.camera;
        look("view", a.view, b.view), look("clip", a.clip, b.clip), look("projection", a.projection, b.projection), look("previous_clip", a.previous_clip, b.previous_clip), look("eye", a.eye, b.eye), look("previous_eye", a.previous_eye, b.previous_eye);
        f->line["changed_behind_the_plan"] = changed, f->line["clip"] = a.clip;
    }
    static u32 kept = 0;
    f->keep = std::getenv("TLG_GBUFFER_DUMP") != nullptr && plan->seen > 100 && kept < 24 && ++kept != 0, f->there[5] = f->keep;
    job->f = f, job->game = s.targets, job->alignment = s.alignment, job->no_prerecord = true;
    {
        const std::scoped_lock lock{g_flights_m};
        g_flights.push_back(f);
    }
    VStream::Enqueue(std::move(job));
    return {};
}
json Report() {
    OwnState& s = S();
    PollTimes(s);
    json refused, programs, not_taken, completed, late;
    Moved between;
    u64 twice = 0;
    {
        const std::scoped_lock lock{s.m};
        between = s.moved_between, twice = s.read_twice;
        refused = s.refused, programs = s.programs_refused, not_taken = s.not_taken, completed = s.completed, late = s.late;
    }
    const std::scoped_lock lock{s.judge_m};
    static constexpr const char* modes[] = {"off", "check", "own", "verify"};
    auto& z=FS();
    return {{"mode", modes[static_cast<u32>(s.mode.load())]},
            {"leading_colour",{{"draws",LS().draws.load()},{"fallback",LS().fallback.load()},
              {"signatures",LS().signatures.load()},{"reservations",LS().reservations.load()},{"materials",LS().materials.load()},{"late_materials",LS().lateMaterials.load()},
              {"checks",LS().checks.load()},{"wrong",LS().wrong.load()},{"visible",LS().visible.load()},
              {"issued",LS().issued.load()},{"recorded",LS().recorded.load()},{"last",LS().last.load()},
              {"game",LS().game.load()},{"refused",LS().refused.load()},{"early",LS().early.load()},{"late",LS().late.load()},
              {"native_gpu",s.gpu[OurLeading].Total()},{"game_gpu",s.gpu[GameLeading].Total()},
              {"native_cpu",LS().nativeCpu.Total()},{"game_cpu",LS().gameCpu.Total()}}},
            {"forward_colour",{{"checks",CS().checks.load()},{"wrong",CS().wrong.load()},{"visible",CS().visible.load()},
              {"issued",CS().issued.load()},{"recorded",CS().recorded.load()},{"last",CS().last.load()},
              {"game",CS().game.load()},{"refused",CS().refused.load()},{"early",CS().early.load()},{"late",CS().late.load()},
              {"native_gpu",s.gpu[OurSorted].Total()},{"game_gpu",s.gpu[GameSorted].Total()},
              {"native_cpu",CS().nativeCpu.Total()},{"game_cpu",CS().gameCpu.Total()}}},
            {"forward_depth",{{"mode",ForwardMode()},{"equal",z.checks.load()},{"wrong",z.wrong.load()},
              {"control",z.controls.load()},{"changed",z.effect.load()},{"issued",z.issued.load()},
              {"recorded",z.recorded.load()},{"last",z.completedValue.load()},{"completed",ForwardMode()?VStream::CompletedValue():0},
              {"refused",z.refused.load()},{"failed",z.failed.load()},{"early",z.early.load()},{"late",z.late.load()}}},
            {"frames", {{"published", s.published.load()}, {"no_place", s.no_place.load()}, {"drawn_by_ours", s.drawn.load()}, {"left_to_the_game", s.left_to_game.load()}}},
            {"refused", refused},
            {"bypass", {{"parts", s.parts.load()}, {"streak", s.streak.load()}, {"taken", s.taken.load()}, {"native_exits",s.native_exits.load()}, {"exit_refusals",s.exit_refusals.load()}, {"objects_not_prepared", s.objects_left.load()}, {"objects_still_prepared", s.objects_prepared.load()}, {"not_taken", not_taken},
                        {"completed_refused", s.completed_refused.load()}, {"completed", completed}, {"completed_for_comparison", s.completed_for_check.load()}, {"planned_again", late}, {"lost_frames", s.lost_frames.load()}, {"drawn_unshifted", s.unshifted.load()}, {"dropped", s.dropped.load()}}},
            {"read_twice", {{"frames", twice}, {"heads", between.heads}, {"sections", between.sections}, {"worlds", between.worlds}, {"poses", between.poses}, {"programs", between.programs}, {"models", between.models}, {"surfaces", between.surfaces}, {"constants", between.constants}}},
            {"extra", {{"drawn", s.extra.drawn}, {"without", s.extra.without}, {"moved", s.extra.moved}, {"moved_skinned", s.extra.moved_skinned}, {"plan", s.extra.plan.Total()}, {"refused", s.extra.refused}}},
            {"runs", {{"frames", s.runs_frames.load()}, {"triangles", s.runs_triangles.load()}, {"kept", s.runs_kept.load()}, {"without_boxes", s.runs_unknown.load()}, {"ranges", s.runs_ranges.load()}, {"meshes", s.runs_meshes.load()}, {"ready", s.runs_ready.load()}, {"refused", s.runs_refused.load()}, {"changed", s.runs_changed.load()}, {"choice", s.runs_choice.Total()}}},
            {"lost", {{"buffers", s.lost_buffers.load()}, {"draws_left_out", s.left_out.load()}}},
            {"programs", {{"kept", s.programs_kept.load()}, {"on_the_shelf", s.programs.Now()->records.size()}, {"not_for_this_pass", programs}}},
            {"planned", {{"bodies", s.bodies.load()}, {"seen", s.seen.load()}, {"draws", s.draws.load()}, {"sections_of_other_passes", s.elsewhere.load()}}},
            {"edited", {{"bodies", s.edits_bodies.load()}, {"models", s.edits_models.load()}, {"surfaces", s.edits_surfaces.load()}, {"clusters", s.edits_clusters.load()}, {"resources", s.edits_resources.load()}, {"removed", s.edits_removed.load()}, {"started_again", s.edits_resets.load()}}},
            {"compared", {{"frames", s.compared.load()}, {"equal_in_every_bit", s.equal.load()}, {"texels_that_differ", s.texels.load()}, {"of_ties", s.ties.load()}, {"of_later_materials", s.newer.load()}, {"of_both", s.both.load()}, {"unexplained", s.unexplained.load()},
                          {"frames_with_unexplained", s.frames_unexplained.load()}, {"controls", s.controls.load()}, {"controls_seen", s.controls_seen.load()}, {"not_comparable", s.not_comparable.load()}}},
            {"scene_thread", {{"view_and_lights", s.scene[0].Total()}, {"main_list", s.scene[1].Total()}, {"other_lists", s.scene[2].Total()}, {"behind_lists", s.scene[3].Total()}, {"tail", s.scene[4].Total()}, {"before", s.scene[5].Total()}, {"take", s.take.Total()}, {"settle", s.settle.Total()}, {"complete", s.complete.Total()}}},
            {"plan_parts", {{"sync", s.plan_parts.sync.load()}, {"select", s.plan_parts.select.load()}, {"plan", s.plan_parts.plan.load()}, {"finish", s.plan_parts.finish.load()}, {"names", s.plan_parts.names.load()}, {"verdict", s.verdict.ns.load()}, {"again", s.again.ns.load()}, {"heads", ReadTimes().heads.load()}, {"mark", ReadTimes().mark.load()}, {"sections", ReadTimes().sections.load()}, {"batches", ReadTimes().batches.load()}, {"clusters", ReadTimes().clusters.load()}, {"states", ReadTimes().states.load()}}},
            {"begin_parts", {{"targets", s.begin_targets.Total()}, {"samplers", s.begin_samplers.Total()}, {"findable", s.begin_findable.Total()}, {"images", s.begin_images.Total()}, {"blocks", s.begin_blocks.Total()}}},
            {"cpu", {{"publish", s.publish.Total()}, {"plan", s.plan.Total()}, {"wait_for_plan", s.wait.Total()}, {"begin", s.begin.Total()}, {"rings", s.rings.Total()}, {"prepare", s.prepare.Total()}, {"encode", s.encode.Total()}}},
            {"gpu", {{"game_depth", s.gpu[GameDepth].Total()}, {"game_colour", s.gpu[GameColour].Total()}, {"our_depth", s.gpu[OurDepth].Total()}, {"our_colour", s.gpu[OurColour].Total()}}},
            {"last", s.last}};
}
} // namespace

bool On() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_GBUFFER_OWN");
        if (e == nullptr || e[0] == 0) return false;
        OwnState& s = S();
        if (const char* n = std::getenv("TLG_GBUFFER_EVERY"); n != nullptr && std::atoi(n) > 0) s.every = static_cast<u32>(std::atoi(n));
        if (const char* l = std::getenv("TLG_GBUFFER_LOG"); l != nullptr) s.log = l;
        if (const char* n = std::getenv("TLG_GBUFFER_PARTS"); n != nullptr) SetParts(static_cast<u32>(std::atoi(n)));
        SetMode(e);
        return true;
    }();
    return on;
}
void SetMode(std::string_view mode) {
    S().mode.store(mode == "check" ? Mode::Check : mode == "1" ? Mode::Own : mode == "verify" ? Mode::Verify : Mode::Off, std::memory_order_relaxed);
}
void SetParts(u32 bits) {
    S().parts.store(bits, std::memory_order_relaxed);
}
void SetFaults(u32 bits) {
    S().faults.store(bits, std::memory_order_relaxed);
}
void KeepProgram(Program&& p) {
    if (!Open()) return RefuseProgram("no device");
    ProgramRec reads;
    ProgramCode code;
    reads.has_pixel = !p.pixel.spirv.empty(), reads.instanced = p.instanced;
    for (const u32 n : {0u, 1u}) {
        const Program::Stage& from = n == 0 ? p.vertex : p.pixel;
        StageInputs& in = n == 0 ? reads.vertex : reads.pixel;
        for (const auto& [kind, slot] : from.buffers) in.buffers.push_back({kind == Program::Reads::Constants ? BufferKind::Constants : kind == Program::Reads::Stream ? BufferKind::Stream : BufferKind::Unused, slot});
        in.images = from.images, in.samplers = from.samplers;
        code.buffers[n] = static_cast<u32>(in.buffers.size()), code.images[n] = static_cast<u32>(in.images.size()), code.samplers[n] = static_cast<u32>(in.samplers.size());
    }
    code.vertex = std::move(p.vertex.spirv), code.pixel = std::move(p.pixel.spirv), code.colour_formats = std::move(p.colour_formats), code.depth_format = p.depth_format;
    code.depth_clamp = p.depth_clamp, code.depth_clip = p.depth_clip, code.negative_one_to_one = p.negative_one_to_one, code.provoking_first = p.provoking_first;
    if (const char* why = S().programs.Add({static_cast<u32>(p.vertex.hash), static_cast<u32>(p.pixel.hash)}, reads, code); why != nullptr) return RefuseProgram(why);
    ++S().programs_kept;
}
void RefuseProgram(const char* why) {
    OwnState& s = S();
    const std::scoped_lock lock{s.m};
    ++s.programs_refused[why];
}
namespace {
/// A place for a frame, for this thread to fill. Frames whose pass never came give theirs up, the oldest first. Null: every place is in use
Input* Place(OwnState& s) {
    const std::scoped_lock lock{s.m};
    Input* in = nullptr;
    for (Input& i : s.inputs) if (in == nullptr && i.state == Input::State::Free) in = &i;
    for (Input& i : s.inputs) if (i.state == Input::State::Planned && (in == nullptr || (in->state == Input::State::Planned && i.serial < in->serial))) in = &i;
    if (in == nullptr) return ++s.no_place, nullptr;
    s.dropped += in->state == Input::State::Planned && in->owned;
    in->state = Input::State::Writing, in->plan = nullptr, in->why.clear(), in->serial = ++s.serial, in->frame_view = 0;
    in->read = in->asked = in->owned = in->bypassed = in->foreign = false, in->left.clear(), in->states.clear();
    const Mode mode = s.mode.load(std::memory_order_relaxed);
    in->facts.frame = in->serial, in->faults = s.faults.load(std::memory_order_relaxed);
    in->compare = (mode == Mode::Check || mode == Mode::Verify) && in->serial % s.every.load(std::memory_order_relaxed) == 0;
    return in;
}
/// The record is another frame's now: no pass may find an older one under it
void Forget(OwnState& s, u64 frame_view, const Input* but) {
    const std::scoped_lock lock{s.m};
    for (Input& i : s.inputs) if (&i != but && i.frame_view == frame_view && (i.state == Input::State::Planned || i.state == Input::State::Pending)) {
        i.frame_view = 0; // (a plan still being made frees its place when it is Planned: the oldest goes first)
        s.dropped += i.owned;
    }
}
void NotTaken(const char* why) {
    OwnState& s = S();
    const std::scoped_lock lock{s.m};
    ++s.not_taken[why];
}
/// May the game leave out what only this pass reads? The camera's list is as the cull left it, at any time before its batches
bool Decide(Input* in, u64 cull_view) {
    OwnState& s = S();
    std::vector<u32>& prepare = in->rest;
    const Mode mode = s.mode.load(std::memory_order_relaxed);
    if ((mode != Mode::Own && mode != Mode::Verify) || (s.parts.load(std::memory_order_relaxed) & PartTake) == 0) return false;
    if (Core::Vkb::Aa::Blocks()) return NotTaken("anti-aliasing"), false;
    if (s.streak.load(std::memory_order_relaxed) < render::StreakToTake) return NotTaken("not enough frames in a row"), false;
    if ((Core::TestDelay::ExtraFrames() != 0 && !Core::TestDelay::ExtraOwn()) || Core::GeometryCapture::On() || Core::C8::View::On() || Core::C8::PassOn(Core::C8::Pass::GBuffer) || Core::C8::PassOn(Core::C8::Pass::ZPass)) return NotTaken("somebody else needs the game's preparation"), false;
    const auto t = Clock::now();
    render::Asked a;
    bool debug = false;
    std::unique_lock known{s.known_m}; // (outside the guard, which leaves a fault without unwinding)
    const bool read = Guarded([&] {
        using NativeGuest::R;
        debug = R<u32>(R<u64>(NativeGuest::Global(NativeGuest::App)) + 0x1f4) != 0; // (batches of the engine's debug views, for any list)
        const u64 list = R<u64>(cull_view + 0x1b0);
        in->listed = R<u32>(cull_view + 0x1b8);
        a = render::Ask(s.known, in->listed, [&](u32 i) { return R<u64>(list + 16ull * i); }, [&](u32 i) { ShadowLive::PrefetchObject(R<u64>(list + 16ull * i)); }, ShadowLive::ReadSignature, prepare, in->left);
    });
    known.unlock();
    if (!NativeExit()) render::KeepLast(prepare, in->left); // (the lighting pass asks whether the list is empty, the pass's end state comes from its last batch)
    const char* why = !read ? "the list cannot be read" : debug ? "debug batches" : a.fresh != 0 ? "a new body" : a.changed != 0 ? "a body changed" : in->left.empty() ? "nothing to leave out" : nullptr;
    s.take.Add(Since(t));
    if (why != nullptr) return in->left.clear(), NotTaken(why), false;
    ++s.taken, s.objects_left += in->left.size(), s.objects_prepared += prepare.size();
    return true;
}
} // namespace
void Look(u64 scene, u64 cull_view) {
    OwnState& s = S();
    s.on_scene = nullptr;
    if (s.mode.load(std::memory_order_relaxed) == Mode::Off || !Open() || (s.parts.load(std::memory_order_relaxed) & PartRead) == 0) return;
    Input* in = Place(s);
    if (in == nullptr) return;
    in->scene = scene, in->cull_view = cull_view, in->gate.store(Input::Closed, std::memory_order_relaxed);
    in->exit.reset();
    in->asked = Decide(in, cull_view), in->twice = (s.parts.load(std::memory_order_relaxed) & PartTwice) != 0;
    {
        const std::scoped_lock lock{s.m};
        in->state = Input::State::Reading, s.to_plan.push_back(in);
    }
    s.wanted.notify_one(), s.on_scene = in;
}
bool Take(std::vector<u32>& prepare) {
    const Input* const in = S().on_scene;
    if (in == nullptr || !in->asked) return false;
    return prepare = in->rest, true;
}
void Ready(u64 scene, u64 cull_view, u64 frame_view, bool foreign) {
    OwnState& s = S();
    Forget(s, frame_view, nullptr);
    if (Input* const in = s.on_scene; in != nullptr) {
        in->frame_view = frame_view, in->foreign = foreign;
        if (in->asked && NativeExit()) {
            // Snapshot residual batches on their writer thread, before
            // opening the planner gate. No guest pointers leave this scope.
            in->order.clear();
            in->shared.clear();
            bool valid=false;
            const bool read=Guarded([&]{
                using NativeGuest::R;
                const auto n=R<u32>(frame_view+0x480);
                if (n>100000 || in->listed>100000 || in->listed!=R<u32>(cull_view+0x1b8)) return;
                const auto list=R<u64>(cull_view+0x1b0);
                for (u32 j=0;j<in->listed;++j) in->order.push_back(R<u64>(list+16ull*j));
                const auto heads=R<u64>(frame_view+0x478);
                for (u32 j=0;j<n;++j) {
                    const auto b=R<u64>(heads+8ull*j);
                    if (!b) return;
                    in->shared.push_back({R<u64>(b+0x70),(R<u16>(b+0x66)&4)!=0,
                        R<u64>(b+0x20)!=0,R<u64>(b+0x38)!=0});
                }
                in->secondary=R<u32>(frame_view+0x6d8)!=0;
                valid=true;
            });
            if (!read || !valid) in->foreign=true;
        }
        in->gate.store(Input::Open, std::memory_order_release), in->gate.notify_one();
        return;
    }
    if (s.mode.load(std::memory_order_relaxed) == Mode::Off || !Open()) return;
    const auto t = Clock::now(); // (read here: TLG_GBUFFER_PARTS without 2)
    Input* const in = Place(s);
    if (in == nullptr) return;
    in->frame_view = frame_view;
    std::optional<Refusal> bad;
    u32 seen = 0;
    const bool read = Guarded([&] {
        bad = ReadFrame(scene, cull_view, frame_view, in->facts, seen);
        if (in->compare) in->engine_order = ShadowLive::ReadEngineSelection(cull_view);
    });
    {
        const std::scoped_lock lock{s.m};
        if (read && !bad && !foreign) in->state = Input::State::Pending, s.to_plan.push_back(in), ++s.published;
        else in->state = Input::State::Planned, in->why = !read ? "the frame cannot be read" : bad ? "the frame's facts: " + bad->detail : "another list's batches are in ours";
    }
    s.wanted.notify_one();
    s.publish.Add(Since(t));
}
bool Settle(std::vector<u32>& complete) {
    OwnState& s = S();
    complete.clear();
    Input* const in = std::exchange(s.on_scene, nullptr);
    if (in == nullptr) return false;
    const auto t = Clock::now();
    if (in->gate.load(std::memory_order_relaxed) == Input::Closed) in->gate.store(Input::Abandoned, std::memory_order_release), in->gate.notify_one();
    std::unique_lock lock{s.m};
    if (render::NoGeometryPlanWait() && !in->read) return false; // (kill test, off: render_core/empty_gpu.h)
    s.planned.wait(lock, [&] { return in->read; });
    s.settle.Add(Since(t));
    if (!in->asked) return false;
    const bool refused = !in->owned;
    if (!refused && !in->compare) return false;
    if (refused) ++s.completed_refused, s.streak.store(0, std::memory_order_relaxed);
    else ++s.completed_for_check;
    in->owned = false, complete = in->left; // (nobody reads `left` again: `read` is set)
    return true;
}
void NoteCompletion(u64 ns) { S().complete.Add(ns); }
void SkinnedPairs(std::vector<PoseBlend::Pair>& out, u64 frame_view) {
    OwnState& s = S();
    const Input* in = s.extra.have ? &s.extra.input : nullptr;
    if (frame_view != 0) { // (as Begin finds the frame; it is taken there)
        in = nullptr;
        std::unique_lock lock{s.m};
        for (const Input& i : s.inputs) if (i.frame_view == frame_view && (i.state == Input::State::Pending || i.state == Input::State::Planned) && (in == nullptr || i.serial > in->serial)) in = &i;
        if (in != nullptr) s.planned.wait(lock, [&] { return in->state != Input::State::Pending; });
        if (in != nullptr && !in->why.empty()) in = nullptr;
    }
    if (in == nullptr) return;
    const Facts& f = in->facts;
    for (const BodyFact& b : f.bodies) {
        if (b.object.path != 1 || b.previous_pose == 0) continue;
        const auto now = f.models.find(b.object.model), before = f.models.find(b.previous_pose);
        if (now == f.models.end() || before == f.models.end() || now->second.vertices.address == 0 || before->second.vertices.address == 0 || now->second.vertices.bytes != before->second.vertices.bytes) continue;
        out.push_back({now->second.vertices.address, before->second.vertices.address, now->second.vertices.bytes, b.object.world, b.previous_world});
    }
}
namespace {
/// A frame the game cannot draw any more and whose plan cannot be used: planned again from its own facts, for the targets and clusters there are now
std::string Again(Input& in) {
    OwnState& s = S();
    const auto t = Clock::now();
    if (!Guarded([&] { ReadClustersAgain(in.facts); })) return "the clusters cannot be read";
    Mirror fresh; // (the planner's own scene is at a later frame by now)
    auto plan = std::make_shared<Planned>();
    std::string why = MakePlan(in.facts, fresh, *s.programs.Now(), s.targets.width, s.targets.height, nullptr, 0, *plan, nullptr, ForwardMode()!=0);
    if (why.empty()) why = MakeDrawJob(plan, true);
    if (why.empty()) in.plan = std::move(plan);
    s.again.Add(Since(t));
    return why;
}
} // namespace
const lighting::GeometryExit* ExitFor(u64 view) {
    return view && view==exitView && publishedExit ? &*publishedExit : nullptr;
}
namespace {
/// A step's facts planned again for the camera as it is in the view record now, its objects moved by `part` of what they moved in the step
std::string PlanMoved(OwnState& s, Input& in, u64 frame_view, float part, std::shared_ptr<Planned>& out) {
    if (!Guarded([&] { ReadCameraAgain(frame_view, in.facts), ReadClustersAgain(in.facts); })) return "the camera cannot be read";
    s.extra.mirror = {};
    if (part != 0) {
        for (auto& b : in.facts.bodies) { // (as RefillObjects moves the game's blocks)
            const auto now = b.object.world;
            const bool moved = render::MovedOn(now.data(), b.previous_world.data(), part, b.object.world.data());
            if (part > 0) b.previous_world = now; // (behind the step's own picture; half way it is in front of it)
            s.extra.moved += moved, s.extra.moved_skinned += moved && b.object.path == 1;
        }
    }
    auto plan = std::make_shared<Planned>();
    const std::string why = MakePlan(in.facts, s.extra.mirror, *s.programs.Now(), s.targets.width, s.targets.height, nullptr, 0, *plan, nullptr, ForwardMode()!=0);
    if (!why.empty()) return why;
    if ((Core::TestDelay::TriangleRuns() & 1) != 0) { // (boxes of its own: the planner's thread is at the next tick)
        s.extra.cut.Step([](u64 address, void* to, std::size_t bytes) { return Guarded([&] { std::memcpy(to, reinterpret_cast<const void*>(address), bytes); }); });
        CullRuns(s.extra.mirror.Get(), in.facts.camera, plan->ours, s.extra.cut, plan->visible);
    }
    return out = std::move(plan), std::string{};
}
/// The second picture of a step (/test_delay?extra_frames=N): moved half a step on; or (PoseBlend::Between) the step itself, behind the half-way one
bool BeginExtra(OwnState& s, u64 rd, u64 frame_view) {
    if (!s.extra.have || s.extra.input.frame_view != frame_view) return ++s.extra.without, false; // (the game prepared that tick: its own pass)
    const auto t = Clock::now();
    Input& in = s.extra.input;
    s.current = &in, in.owned = true, in.why.clear();
    std::string why = FindTargets(rd, s.targets);
    if (why.empty()) (void)FindSamplers(rd, s.samplers_depth, s.samplers_colour); // (what could be made, and the last pass's for the rest)
    std::shared_ptr<Planned> plan = std::exchange(s.extra.step_plan, nullptr);
    if (why.empty() && !plan) {
        const bool on = Core::TestDelay::ExtraObjects() >= 2 && Core::TestDelay::ExtraFrames() == 1 && !PoseBlend::Between();
        why = PlanMoved(s, in, frame_view, on ? 0.5f : 0.0f, plan);
    }
    if (why.empty()) why = MakeDrawJob(plan, true);
    if (why.empty()) in.plan = std::move(plan);
    s.extra.plan.Add(Since(t));
    if (!why.empty()) {
        const std::scoped_lock lock{s.m};
        ++s.extra.refused[why];
        s.current->plan = nullptr, s.current = nullptr;
        return false;
    }
    if (in.exit) exitView = frame_view, publishedExit = in.exit;
    return ++s.extra.drawn, true;
}
} // namespace
bool Begin(u64 rd, u64 frame_view) {
    forwardPlan.reset();
    colourPlan.reset();
    leadingPlan.reset();
    colourCamera=0;
    colourGeneration.reset();
    exitView=0;
    publishedExit.reset();
    OwnState& s = S();
    Release(), s.comparing = false, s.ready = nullptr;
    if (Core::NativeRenderScene::ExtraImage()) return BeginExtra(s, rd, frame_view);
    const Mode mode = s.mode.load(std::memory_order_relaxed);
    const auto t = Clock::now();
    {
        std::unique_lock lock{s.m};
        const auto is = [&](const Input& i) { return i.frame_view == frame_view && (i.state == Input::State::Pending || i.state == Input::State::Planned); };
        for (Input& i : s.inputs) if (is(i) && (s.current == nullptr || i.serial > s.current->serial)) s.current = &i;
        if (s.current != nullptr && s.current->state == Input::State::Pending) {
            const auto w = Clock::now();
            s.planned.wait(lock, [&] { return s.current->state != Input::State::Pending; });
            s.wait.Add(Since(w));
        }
        if (s.current != nullptr) s.current->state = Input::State::Taken;
    }
    const bool must = s.current != nullptr && s.current->owned; // (whatever the mode is by now: the game has not prepared the frame)
    if (!must && (mode == Mode::Off || !Open())) {
        Release();
        if (Open() && s.off_frames++ % 4 == 0) Core::Vkb::Graphics::FlushBatch(), StartGameTime(GameDepth); // (the game's own pass is timed here too, or there is nothing to compare with)
        return false;
    }
    const auto targets_from = Clock::now();
    const std::string no_targets = FindTargets(rd, s.targets);
    s.begin_targets.Add(Since(targets_from));
    std::string why = no_targets;
    if (why.empty()) {
        const std::scoped_lock lock{s.m};
        s.width = s.targets.width, s.height = s.targets.height;
    }
    if (why.empty() && Core::Vkb::Aa::Running() && !Core::Vkb::Aa::OwnPasses()) {
        if (must) ++s.unshifted; // (it was switched on behind Take: one frame without its offset, not one without its geometry)
        else why = "anti-aliasing shifts the pass below a texel, which ours does not do yet";
    }
    if (why.empty() && s.current == nullptr) why = "the frame was not published";
    if (why.empty()) why = s.current->why;
    const bool planned = s.current != nullptr && s.current->why.empty(); // (a plan refused for a body says nothing against the others: that body is not known, so no frame with it is taken)
    if (why.empty() && must && (s.faults.load(std::memory_order_relaxed) & fault::Late) != 0) why = "a fault was asked for";
    if (why.empty() && (s.current->plan->targets.width != s.targets.width || s.current->plan->targets.height != s.targets.height)) why = "planned for targets of another size";
    const auto samplers_from = Clock::now();
    if (no_targets.empty() && (why.empty() || must)) {
        const std::string no = FindSamplers(rd, s.samplers_depth, s.samplers_colour);
        s.begin_samplers.Add(Since(samplers_from));
        if (why.empty() && !must) why = no; // (must: what could be made, and the last pass's for the rest)
    }
    const bool compare = !must && (mode == Mode::Check || mode == Mode::Verify) && why.empty() && s.current->compare;
    const bool own = must || ((mode == Mode::Own || mode == Mode::Verify) && !compare);
    s.extra.step_plan = nullptr;
    if (why.empty() && must && PoseBlend::HalfWay()) { // the half-way picture: planned here for where things stand in it; the step's own plan waits for the second one
        const auto h = Clock::now();
        std::shared_ptr<Planned> moved;
        if (const std::string no = PlanMoved(s, *s.current, frame_view, -0.5f, moved); no.empty()) s.extra.step_plan = std::exchange(s.current->plan, std::move(moved));
        else { const std::scoped_lock lock{s.m}; ++s.extra.refused["half way: " + no]; }
        s.extra.plan.Add(Since(h));
    }
    if (why.empty() && own) {
        const auto r = Clock::now();
        why = StepRings(*s.current->plan), s.rings.Add(Since(r));
        if (why.empty()) why = MakeDrawJob(s.current->plan, must);
    }
    if (must && !why.empty() && no_targets.empty()) {
        const std::string first = why;
        why = Again(*s.current);
        const std::scoped_lock lock{s.m};
        ++s.late[why.empty() ? first : first + "; then: " + why];
    }
    if (compare) {
        for (Copies* c : {&CT().cleared, &CT().work}) if (const char* no = c->Make(s.targets); no != nullptr) why = no;
    }
    if (!why.empty()) Refuse(why), s.lost_frames += must;
    if (!why.empty() && (must || planned)) s.streak.store(0, std::memory_order_relaxed);
    s.comparing = compare && why.empty();
    const bool ours = own && why.empty();
    if (ours && must && s.current->exit) {
        exitView=frame_view;
        publishedExit=s.current->exit;
        ++s.native_exits;
    }
    if (s.comparing) {
        Core::Vkb::Graphics::FlushBatch(); // (what is drawn so far goes into the stream first)
        auto job = MakeJob<StartJob>(VStream::Work::Other);
        job->from = s.targets, job->depth = true;
        VStream::Enqueue(std::move(job));
    }
    if (!ours) {
        ++s.left_to_game, Core::Vkb::Graphics::FlushBatch(), StartGameTime(GameDepth);
        if (!s.comparing) Release();
    }
    s.begin.Add(Since(t));
    return ours;
}
void BeforeColour() {
    OwnState& s = S();
    if (s.mode.load(std::memory_order_relaxed) == Mode::Off && !s.comparing && !s.game_time) return;
    StopGameTime();
    if (s.comparing) {
        Core::Vkb::Graphics::FlushBatch();
        auto job = MakeJob<StartJob>(VStream::Work::Other);
        job->from = s.targets, job->depth = false;
        VStream::Enqueue(std::move(job));
    }
    StartGameTime(GameColour);
}
void After() {
    OwnState& s = S();
    StopGameTime();
    if (!s.comparing) return;
    s.comparing = false;
    Core::Vkb::Graphics::FlushBatch();
    std::string why = StepRings(*s.current->plan);
    if (why.empty()) why = MakeCompareJob(*s.current);
    if (!why.empty()) ++s.not_comparable, Refuse("not compared: " + why);
    else ++s.streak;
    Release();
}
void NotePart(Part part, u64 ns) { S().scene[static_cast<u32>(part)].Add(ns); }
void NoteState(u64 rd, bool ours) {
    static const char* const to = std::getenv("TLG_GBUFFER_STATE");
    static u32 n = 0;
    if (to == nullptr || S().mode.load(std::memory_order_relaxed) == Mode::Off || ++n % 16 != 0) return;
    static auto* out = new std::ofstream{to, std::ios::binary}; // (records: ours as u64, the context's address, 0x13100 bytes)
    std::vector<char> bytes(0x13100);
    u64 head[2]{ours, 0};
    if (!Guarded([&] { head[1] = NativeGuest::R<u64>(rd + 0x2d8), std::memcpy(bytes.data(), reinterpret_cast<const void*>(head[1]), bytes.size()); })) return;
    out->write(reinterpret_cast<const char*>(head), sizeof head), out->write(bytes.data(), static_cast<std::streamsize>(bytes.size())), out->flush();
}
namespace {
// Reference and probe use the same camera. Copies of the initial and final
// depth/stencil also prove that the additional geometry actually changed it.
struct ForwardJob {
    u32 width{},height{};
    u64 pixels{};
    std::shared_ptr<Planned> plan;
    std::array<ImageBinding,TargetCount> targets{};
    Bound bound;
    Blocks blocks;
    std::shared_ptr<const void> pins;
    vk::Image copy{};
    vk::ImageView view{};
    VmaAllocation allocation{};
    HostBuffer read;
    std::atomic<u64> done{};
    bool missing{};
    ~ForwardJob() {
        if (view) Vkb::Device::Instance().GetDevice().destroyImageView(view);
        if (copy) vmaDestroyImage(Vkb::Device::Instance().GetAllocator(),static_cast<VkImage>(copy),allocation);
    }
    bool Private() {
        width=plan->targets.width,height=plan->targets.height,pixels=u64(width)*height;
        auto& d=Vkb::Device::Instance();
        if (!read.Make(d.GetAllocator(),15*pixels,HostBuffer::For::Reading)) return false;
        using U=vk::ImageUsageFlagBits;
        const vk::ImageCreateInfo ci{.imageType=vk::ImageType::e2D,.format=vk::Format::eD32SfloatS8Uint,
            .extent={width,height,1},.mipLevels=1,.arrayLayers=1,.samples=vk::SampleCountFlagBits::e1,
            .usage=U::eTransferDst|U::eTransferSrc|U::eDepthStencilAttachment};
        VkImage image{};
        VmaAllocationCreateInfo alloc{};
        alloc.usage=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(d.GetAllocator(),reinterpret_cast<const VkImageCreateInfo*>(&ci),&alloc,&image,&allocation,nullptr)!=VK_SUCCESS) return false;
        copy=image;
        auto v=d.GetDevice().createImageView({.image=copy,.viewType=vk::ImageViewType::e2D,
            .format=ci.format,.subresourceRange={Both,0,1,0,1}});
        if (v.result!=vk::Result::eSuccess) return false;
        view=v.value;
        return true;
    }
    void Read(vk::CommandBuffer cb,vk::Image image,u64 index) {
        for (auto a:{vk::ImageAspectFlagBits::eDepth,vk::ImageAspectFlagBits::eStencil})
            cb.copyImageToBuffer(image,vk::ImageLayout::eGeneral,read.Handle(),
                vk::BufferImageCopy{.bufferOffset=pixels*(5*index+(a==vk::ImageAspectFlagBits::eDepth?0:4)),
                     .imageSubresource={a,0,0,1},.imageExtent={width,height,1}});
    }
    void Encode(vk::CommandBuffer cmd) {
        VStream::BreakPass(cmd);
        auto uses=ReadsOf(bound);
        auto target=targets[DepthTarget];
        uses.push_back(VStream::ImageUse(target.image,!copy));
        VStream::Hazard(cmd,uses,copy?VStream::Agent::Transfer:VStream::Agent::Graphics);
        auto output=targets;
        if (copy) {
            const vk::ImageMemoryBarrier2 b{.srcStageMask=vk::PipelineStageFlagBits2::eAllCommands,
                .dstStageMask=vk::PipelineStageFlagBits2::eAllCommands,.dstAccessMask=vk::AccessFlagBits2::eMemoryWrite,
                .oldLayout=vk::ImageLayout::eUndefined,.newLayout=vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
                .image=copy,.subresourceRange={Both,0,1,0,1}};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount=1,.pImageMemoryBarriers=&b});
            Everything(cmd);
            CopyImage(cmd,target.image,{Both,0,1,0,1},copy,DepthTarget,width,height);
            Read(cmd,target.image,0);
            Everything(cmd);
            output[DepthTarget]={copy,view,vk::ImageLayout::eGeneral};
        }
        auto& job=plan->ours[0];
        auto names=BindingsOf(*plan,bound,0,job.schedule->pass,blocks,output);
        missing=S().programs.Backend().Encode(cmd,job.commands,names)!=0;
        Vkb::Graphics::ForgetDrawState();
        if (missing) ++FS().failed;
        if (copy) {
            Everything(cmd);
            Read(cmd,copy,1);
            Everything(cmd);
        } else {
            ++FS().recorded;
            VStream::WhenValue([](u64 v){FS().completedValue=v;});
        }
    }
};
thread_local ForwardProof proof;
thread_local std::shared_ptr<ForwardJob> compareForward;
thread_local std::vector<std::shared_ptr<ForwardJob>> pendingForward;
void PollForward() {
    const auto reached=VStream::CompletedValue();
    std::erase_if(pendingForward,[&](const auto& job) {
        const auto v=job->done.load();
        if (!v || v>reached) return false;
        const auto n=job->pixels;
        const auto* initial=job->read.template As<u8>();
        const auto* ours=initial+5*n;
        const auto* game=ours+5*n;
        auto& stats=FS();
        const bool changed=std::memcmp(initial,game,5*n)!=0;
        if (changed) ++stats.effect;
        if (!job->missing && !std::memcmp(ours,game,5*n)) {
            ++stats.checks;
            if (proof.Same(*job->plan)) {
                ++proof.equal;
                if (changed) ++proof.controls;
            }
            // Deliberately omit the entire private pass. It must differ
            // from the original in frames with a visible contribution.
            if (changed) ++stats.controls;
        } else {
            ++stats.wrong;
            u32 depth=0,stencil=0;
            for (u32 i=0;i<n;++i) {
                depth+=std::memcmp(ours+4*i,game+4*i,4)!=0;
                stencil+=ours[4*n+i]!=game[4*n+i];
            }
            std::fprintf(stderr,"forward-depth mismatch depth=%u stencil=%u missing=%d\n",depth,stencil,int(job->missing));
        }
        return true;
    });
}
} // namespace
bool BeginForwardDepth(u64 rd,u64 camera,u64 dsv) {
    if (!ForwardMode() || !LightingOwn::GraphOn()) return false;
    PollForward();
    auto p=std::exchange(forwardPlan,{});
    auto& z=FS();
    const int mode=LightingOwn::GraphMode();
    if (mode==0) return false;
    if (mode==3) { ++z.early; return false; }
    if (!p || !camera || !dsv || z.wrong || z.failed || Vkb::Aa::On()) return false;
    const auto refuse=[&](const char* reason) {
        auto k=++z.refused;
        if (k<10 || k%100==0) std::fprintf(stderr,"forward-depth refusal %s\n",reason);
        return false;
    };
    proof.Observe(*p);
    const bool ready=proof.Ready();
    const bool take=ForwardMode()==2 && mode==2 && ready && pendingForward.empty();
    if (!take && mode!=4 && (ready || pendingForward.size()>=3)) return false;
    if (!p->ours[0].schedule || !p->draws || !p->targets.width || !p->targets.height)
        return refuse("shape");
    using NativeGuest::R;
    u64 dst{};
    bool ok=false;
    if (!Guarded([&]{
        dst=R<u64>(dsv+0x10);
        ok=!R<u64>(rd+0x8930) && R<u32>(camera+0x768)==p->draws;
    }) || !ok) return refuse("camera");
    auto j=std::make_shared<ForwardJob>();
    j->plan=p;
    Vkb::Attachment a;
    if (!Vkb::AttachmentFor(dst,vk::Format::eD32SfloatS8Uint,{},a) || !a.has_stencil) return refuse("depth");
    j->targets[DepthTarget]={a.image,a.view,vk::ImageLayout::eGeneral};
    std::vector<Vkb::DeviceBorrow> refs;
    auto observe=[&](Vkb::ContentAsk ask,vk::ImageView v={}) {
        Vkb::ContentFacts c{};
        Vkb::PeekContents({&ask,1},{&c,1});
        refs.push_back({ask,c,v});
        return c;
    };
    auto target=observe({.view=dst},a.view);
    if (!LightingOwn::CameraSource(camera,target.id,target.handle) ||
        target.handle!=reinterpret_cast<u64>(static_cast<VkImage>(a.image))) return refuse("unpublished source");
    auto& s=S();
    auto& d=*p->ours[0].schedule;
    if (FindImages(*p,j->bound) || FindBuffers(*p,s.alignment,p->streams,j->bound)) return refuse("binding");
    for (u32 i=0;i<p->used.images.size();++i) {
        auto& image=j->bound.images[i];
        auto actual=observe({.view=p->used.images[i].second},image.view);
        if (image.image==a.image || actual.handle!=reinterpret_cast<u64>(static_cast<VkImage>(image.image))) return refuse("sampled view");
    }
    for (u32 i=0;i<p->used.buffers.size();++i) {
        auto& buf=j->bound.buffers[i];
        auto& fact=p->used.buffers[i].second;
        auto current=observe({fact.address,fact.bytes});
        if (current.handle!=reinterpret_cast<u64>(static_cast<VkBuffer>(buf.buffer)) || current.offset!=buf.offset) return refuse("buffer owner");
    }
    j->bound.samplers[0]=s.samplers_depth;
    if (!(j->pins=Vkb::PinDeviceObjects(refs)) || !j->blocks.Put(d.pass,s.alignment)) return refuse("lease");
    std::string why;
    if (!s.programs.Backend().Resolves(d,BindingsOf(*p,j->bound,0,d.pass,j->blocks,j->targets),why)) return refuse(why.c_str());
    if (take || mode==4) {
        const auto matches=[&](u32 i,u64 object,u64 material,u32 first,u32 count,bool twoSided) {
            if (i>=p->sections.size()) return false;
            const auto& x=p->sections[i];
            return x.object==object && x.material==material && x.first==first &&
                   x.count==count && (x.cull==Cull::None)==twoSided;
        };
        if (!NativeZPassGen::ForwardDepthState(rd,camera,p->draws,matches,take)) return refuse("CPU state");
        if (mode==4) { ++z.late; return false; }
    }
    if (!take && !j->Private()) return refuse("private image");
    Vkb::Graphics::FlushBatch();
    VStream::NoPrerecordNext();
    Defer([j](vk::CommandBuffer cb){ VStream::KeepForCommand(j); j->Encode(cb); });
    if (take) ++z.issued;
    else compareForward=j;
    return take;
}
void EndForwardDepth() {
    if (!compareForward) return;
    auto j=std::exchange(compareForward,{});
    Vkb::Graphics::FlushBatch();
    VStream::NoPrerecordNext();
    Defer([j](vk::CommandBuffer cb) {
        VStream::KeepForCommand(j);
        VStream::BreakPass(cb);
        auto image=j->targets[DepthTarget].image;
        VStream::Hazard(cb,{VStream::ImageUse(image,false)},VStream::Agent::Transfer);
        Everything(cb);
        j->Read(cb,image,2);
        Everything(cb);
        VStream::WhenValue([j](u64 v){j->done=v;});
    });
    pendingForward.push_back(std::move(j));
}

#include "geometry_live/forward_colour.inc"

Counted Draw() {
    OwnState& s = S();
    if (ForwardMode()) {
        const auto& p=*s.current->plan;
        forwardPlan=p.forward;
        if (ForwardColourOn() && forwardPlan) {
            colourPlan=p.sorted_colour;
            leadingPlan=p.leading_colour;
            colourCamera=s.current->frame_view;
            colourGeneration=forwardPlan->generation;
        }
        if (!forwardPlan && !p.forward_refusal.empty()) {
            auto k=++FS().refused;
            if (k<5 || k%100==0) std::fprintf(stderr,"forward-depth plan %s\n",p.forward_refusal.c_str());
        }
    }
    const Counted c{s.current->plan->draws, s.current->plan->triangles};
    Core::Vkb::Graphics::FlushBatch();
    VStream::Enqueue(std::move(s.ready));
    ++s.drawn, ++s.streak;
    Release();
    return c;
}
bool TryPlanValues(std::function<void()> work) {
    auto& s=S();
    std::unique_lock lock{s.m,std::try_to_lock};
    if (!lock || s.extra_plan) return false;
    s.extra_plan=std::move(work);
    lock.unlock();
    s.wanted.notify_one();
    return true;
}
} // namespace Core::GeometryOwn
