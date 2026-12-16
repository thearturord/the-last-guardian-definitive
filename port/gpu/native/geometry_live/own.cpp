// SPDX-License-Identifier: GPL-2.0-or-later
#include "geometry_live/own.h"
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
#include "geometry_live/plan.h"
#include "geometry_live/programs.h"
#include "geometry_live/reader.h"
#include "geometry_live/verdict.h"
#include "native/native_debug_server.h"
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/native_vkb.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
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
namespace {
using Clock = std::chrono::steady_clock;
u64 Since(Clock::time_point t) { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }
template <class F>
bool Guarded(F&& fn) {
    return NativeDraw::GuardedCall([](void* p) { (*static_cast<std::remove_reference_t<F>*>(p))(); }, &fn);
}
struct Meter {
    std::atomic<u64> ns{0}, n{0};
    void Add(u64 t) { ns.fetch_add(t, std::memory_order_relaxed), n.fetch_add(1, std::memory_order_relaxed); }
    [[nodiscard]] json Total() const { return {{"ns", ns.load()}, {"n", n.load()}}; } ///< (for windows: two reports subtracted)
};
constexpr u32 TargetCount = Colours + 1, DepthTarget = Colours;
constexpr u32 RefuseFault = 16;
enum class Mode : u8 { Off, Check, Own };
enum Timed : u32 { GameDepth, GameColour, OurDepth, OurColour, TimedCount };

struct Input {
    enum class State : u8 { Free, Writing, Pending, Planned, Taken };
    State state{State::Free};
    u64 frame_view{}, serial{};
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
/// A pass's constant blocks in the host ring
struct Blocks {
    VStream::Slice slice;
    std::vector<u64> at;
    void Put(const Pass& p, u64 align) {
        u64 used = 0;
        for (const auto& b : p.blocks) at.push_back(used), used += (b.bytes + align - 1) & ~(align - 1);
        slice = VStream::HostRing(std::max<u64>(used, align), align);
        for (u32 i = 0; i < p.blocks.size(); ++i) Write(i, p.Bytes(i));
    }
    void Write(u32 block, std::span<const u8> bytes) const { std::memcpy(static_cast<u8*>(slice.data) + at[block], bytes.data(), bytes.size()); }
};
using PairBlocks = std::array<Blocks, 2>;

struct OwnState {
    std::atomic<Mode> mode{Mode::Off};
    std::atomic<u32> faults{0}, every{8};
    std::string log;
    Programs programs;
    std::once_flag opened;
    bool device_ready{};
    u64 alignment{256};

    std::mutex m;
    std::condition_variable planned, wanted;
    std::array<Input, 4> inputs;
    std::deque<Input*> to_plan;
    u64 serial{};
    bool runs{};
    u32 width{}, height{}; ///< of the targets the last pass had
    std::map<std::string, u64> refused, programs_refused;
    Mirror mirror; ///< the planner thread's

    // the render thread's, from Begin to the end of the pass
    Input* current{};
    TargetSet targets;
    SamplerSet samplers_depth{}, samplers_colour{};
    std::unique_ptr<VStream::Job> ready;
    bool comparing{};
    PassTimer::Ticket game_time;

    PassTimer timer;
    std::array<Meter, TimedCount> gpu;
    Meter publish, plan, wait, begin, prepare, encode, rings;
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
void Refuse(const std::string& why) {
    OwnState& s = S();
    const std::scoped_lock lock{s.m};
    ++s.refused[why];
}
json Report();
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
            s.wanted.wait(lock, [&] { return !s.to_plan.empty(); });
            in = s.to_plan.front(), s.to_plan.pop_front(), width = s.width, height = s.height;
        }
        const auto t = Clock::now();
        auto plan = std::make_shared<Planned>();
        const auto shelf = s.programs.Now();
        const std::string why = width == 0 ? "no pass has shown its targets yet" : (in->faults & RefuseFault) != 0 ? "a fault was asked for" : MakePlan(in->facts, s.mirror, *shelf, width, height, in->compare ? &in->engine_order : nullptr, in->faults, *plan);
        s.plan.Add(Since(t));
        if (why.empty()) {
            const auto& e = plan->edits;
            s.edits_bodies += e.bodies, s.edits_models += e.models, s.edits_surfaces += e.surfaces, s.edits_clusters += e.clusters, s.edits_resources += e.resources, s.edits_removed += e.removed, s.edits_resets += e.resets;
            s.bodies += plan->bodies, s.seen += plan->seen, s.draws += plan->draws, s.elsewhere += plan->elsewhere;
        }
        {
            const std::scoped_lock lock{s.m};
            in->why = why, in->plan = why.empty() ? std::move(plan) : nullptr, in->state = Input::State::Planned;
        }
        s.planned.notify_all();
    }
}

// ----- resolving
bool FindImages(const Planned& p, Bound& b) {
    for (const auto& [k, view] : p.used.images) {
        ImageBinding i{.layout = vk::ImageLayout::eGeneral};
        if (!Core::Vkb::ViewForCompute(view, vk::ImageViewType::e2D, vk::CommandBuffer{}, i.view, &i.image)) return false;
        b.images.push_back(i);
    }
    return true;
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
/// Buffers bound as storage, which the device wants aligned
std::set<Key> StreamsOf(const Planned& p) {
    std::set<Key> k;
    for (const Drawn& d : p.ours) if (d.schedule != nullptr) for (const render::Use& u : d.schedule->uses) if (u.stage == render::Stage::Vertex) k.insert(u.resource);
    return k;
}
Bindings BindingsOf(const Planned& p, const Bound& b, u32 pass, const Pass& described, const Blocks& blocks, std::span<const ImageBinding> targets) {
    return {.buffer = [&](const Key& k) -> std::optional<BufferBinding> {
                const u32 i = p.used.Place(k);
                return i < b.buffers.size() && b.buffers[i].buffer ? std::optional{b.buffers[i]} : std::nullopt;
            },
            .block = [&](u32 i) { return BufferBinding{blocks.slice.buffer, blocks.slice.offset + blocks.at[i], described.blocks[i].bytes}; },
            .image = [&, targets](const Key& k) -> std::optional<ImageBinding> {
                if (k == p.targets.depth) return targets[DepthTarget];
                for (u32 t = 0; t < Colours; ++t) if (k == p.targets.colour[t]) return targets[t];
                const u32 i = p.used.Place(k);
                return i != ~0u && i >= b.buffers.size() && i - b.buffers.size() < b.images.size() ? std::optional{b.images[i - b.buffers.size()]} : std::nullopt;
            },
            .sampler = [&, pass](u32 n) { return n < 16 ? b.samplers[pass][n] : vk::Sampler{}; }};
}
std::vector<VStream::Use> ReadsOf(const Bound& b) {
    std::vector<VStream::Use> uses;
    for (const BufferBinding& x : b.buffers) if (x.buffer) uses.push_back(VStream::BufferUse(x.buffer, x.offset, x.bytes, false));
    for (const ImageBinding& x : b.images) uses.push_back(VStream::ImageUse(x.image, false));
    return uses;
}

/// Ours in the game's targets
struct DrawJob final : VStream::Job {
    std::shared_ptr<Planned> plan;
    Bound bound;
    std::array<ImageBinding, TargetCount> targets;
    PairBlocks blocks;
    std::set<Key> streams;
    u64 alignment{};
    std::array<PassTimer::Ticket, 2> time;
    bool prepared{};

    [[nodiscard]] u8 PassKind() const override { return 1; }
    void Prepare() override {
        const auto t = Clock::now();
        prepared = true, S().lost_buffers += FindBuffers(*plan, alignment, streams, bound), S().prepare.Add(Since(t));
    }
    void Run(vk::CommandBuffer cmd) override {
        if (!prepared) Prepare();
        const auto t = Clock::now();
        OwnState& s = S();
        VStream::BreakPass(cmd);
        for (u32 n = 0; n < 2; ++n) {
            const Drawn& d = plan->ours[n];
            if (d.schedule != nullptr) {
                auto uses = ReadsOf(bound);
                uses.push_back(VStream::ImageUse(targets[DepthTarget].image, true));
                if (n == 1) for (u32 c = 0; c < Colours; ++c) uses.push_back(VStream::ImageUse(targets[c].image, true));
                (void)VStream::Hazard(cmd, uses, VStream::Agent::Graphics);
            }
            s.timer.Start(cmd, time[n]);
            if (d.schedule != nullptr) s.left_out += s.programs.Backend().Encode(cmd, d.commands, BindingsOf(*plan, bound, n, d.schedule->pass, blocks[n], targets));
            s.timer.Mark(cmd, time[n], 1), s.timer.Finish(cmd, time[n], 2);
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
    std::set<Key> streams;
    u64 alignment{};
    bool prepared{};
    /// In stream order, so behind the game's pass: whatever version of a material its draws took, it is published by now
    void Prepare() override {
        prepared = true;
        S().lost_buffers += FindBuffers(*f->plan, alignment, streams, bound);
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
    if (s.game_time) Defer([t = s.game_time](vk::CommandBuffer cmd) { VStream::BreakPass(cmd), S().timer.Start(cmd, t); });
}
void StopGameTime() {
    OwnState& s = S();
    if (!s.game_time) return;
    Core::Vkb::Graphics::FlushBatch(); // (the pass's last draws)
    Defer([t = std::exchange(s.game_time, {})](vk::CommandBuffer cmd) { VStream::BreakPass(cmd), S().timer.Mark(cmd, t, 1), S().timer.Finish(cmd, t, 2); });
}
void Release() {
    OwnState& s = S();
    if (s.current == nullptr) return;
    const std::scoped_lock lock{s.m};
    s.current->state = Input::State::Free, s.current->plan = nullptr, s.current = nullptr;
}
std::string MakeDrawJob(const std::shared_ptr<Planned>& plan) {
    OwnState& s = S();
    auto job = MakeJob<DrawJob>(VStream::Work::Draw);
    for (u32 t = 0; t < TargetCount; ++t) {
        Core::Vkb::Attachment a;
        if (!Core::Vkb::AttachmentFor(s.targets.view[t], s.targets.image[t].format, {}, a) || !a.view) return "a target cannot be drawn into";
        job->targets[t] = {a.image, a.view, vk::ImageLayout::eGeneral};
    }
    if (std::string why = Findable(*plan); !why.empty()) return why;
    if (!FindImages(*plan, job->bound)) return "a texture is not there";
    job->bound.samplers = {s.samplers_depth, s.samplers_colour};
    for (u32 n = 0; n < 2; ++n) if (plan->ours[n].schedule != nullptr) job->blocks[n].Put(plan->ours[n].schedule->pass, s.alignment);
    job->plan = plan, job->streams = StreamsOf(*plan), job->alignment = s.alignment, job->weight = std::max(plan->draws, 1u);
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
    f->plan = plan, f->width = s.targets.width, f->height = s.targets.height, f->stride = Flight::StrideFor(f->width, f->height), f->faults = in.faults;
    f->there = {true, true, plan->ties.has_value(), false, false};
    if (!FindImages(*plan, job->bound)) return "a texture is not there";
    if (!f->host.Make(Core::Vkb::Device::Instance().GetAllocator(), Pictures * f->stride, HostBuffer::For::Reading)) return "no memory for the copies";
    job->bound.samplers = {s.samplers_depth, s.samplers_colour};
    for (u32 v = 0; v < 4; ++v) {
        const Pair* pair = (v & 1) == 0 ? &plan->ours : plan->ties ? &*plan->ties : nullptr;
        if (pair != nullptr) for (u32 n = 0; n < 2; ++n) if ((*pair)[n].schedule != nullptr) job->blocks[v][n].Put((*pair)[n].schedule->pass, s.alignment);
    }
    f->line = {{"frame", in.facts.frame}, {"bodies", plan->bodies}, {"seen", plan->seen}, {"draws", plan->draws}, {"camera", Numbers(in.facts.camera)}, {"moved_among_equals", plan->moved}, {"only_among_equals", plan->only_ties},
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
    job->f = f, job->game = s.targets, job->streams = StreamsOf(*plan), job->alignment = s.alignment, job->no_prerecord = true;
    {
        const std::scoped_lock lock{g_flights_m};
        g_flights.push_back(f);
    }
    VStream::Enqueue(std::move(job));
    return {};
}
json Report() {
    OwnState& s = S();
    s.timer.Poll([&](u32 kind, std::span<const u64> ns) { if (kind < s.gpu.size() && !ns.empty()) s.gpu[kind].Add(ns[0]); });
    json refused, programs;
    {
        const std::scoped_lock lock{s.m};
        refused = s.refused, programs = s.programs_refused;
    }
    const std::scoped_lock lock{s.judge_m};
    static constexpr const char* modes[] = {"off", "check", "own"};
    return {{"mode", modes[static_cast<u32>(s.mode.load())]},
            {"frames", {{"published", s.published.load()}, {"no_place", s.no_place.load()}, {"drawn_by_ours", s.drawn.load()}, {"left_to_the_game", s.left_to_game.load()}}},
            {"refused", refused},
            {"lost", {{"buffers", s.lost_buffers.load()}, {"draws_left_out", s.left_out.load()}}},
            {"programs", {{"kept", s.programs_kept.load()}, {"on_the_shelf", s.programs.Now()->records.size()}, {"not_for_this_pass", programs}}},
            {"planned", {{"bodies", s.bodies.load()}, {"seen", s.seen.load()}, {"draws", s.draws.load()}, {"sections_of_other_passes", s.elsewhere.load()}}},
            {"edited", {{"bodies", s.edits_bodies.load()}, {"models", s.edits_models.load()}, {"surfaces", s.edits_surfaces.load()}, {"clusters", s.edits_clusters.load()}, {"resources", s.edits_resources.load()}, {"removed", s.edits_removed.load()}, {"started_again", s.edits_resets.load()}}},
            {"compared", {{"frames", s.compared.load()}, {"equal_in_every_bit", s.equal.load()}, {"texels_that_differ", s.texels.load()}, {"of_ties", s.ties.load()}, {"of_later_materials", s.newer.load()}, {"of_both", s.both.load()}, {"unexplained", s.unexplained.load()},
                          {"frames_with_unexplained", s.frames_unexplained.load()}, {"controls", s.controls.load()}, {"controls_seen", s.controls_seen.load()}, {"not_comparable", s.not_comparable.load()}}},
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
        SetMode(e);
        return true;
    }();
    return on;
}
void SetMode(std::string_view mode) {
    S().mode.store(mode == "check" ? Mode::Check : mode == "1" ? Mode::Own : Mode::Off, std::memory_order_relaxed);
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
void Publish(u64 scene, u64 cull_view, u64 frame_view) {
    OwnState& s = S();
    const Mode mode = s.mode.load(std::memory_order_relaxed);
    if (mode == Mode::Off || !Open()) return;
    const auto t = Clock::now();
    Input* in = nullptr;
    {
        const std::scoped_lock lock{s.m};
        for (Input& i : s.inputs) if (i.state == Input::State::Planned && i.frame_view == frame_view) in = &i; // (its pass never came)
        for (Input& i : s.inputs) if (in == nullptr && i.state == Input::State::Free) in = &i;
        for (Input& i : s.inputs) if (i.state == Input::State::Planned && (in == nullptr || (in->state == Input::State::Planned && in->frame_view != frame_view && i.serial < in->serial))) in = &i;
        if (in == nullptr) { ++s.no_place; return; }
        in->state = Input::State::Writing, in->plan = nullptr, in->serial = ++s.serial;
    }
    in->frame_view = frame_view, in->facts.frame = in->serial, in->faults = s.faults.load(std::memory_order_relaxed);
    in->compare = mode == Mode::Check && in->serial % s.every.load(std::memory_order_relaxed) == 0;
    std::optional<Refusal> bad;
    u32 seen = 0;
    const bool read = Guarded([&] {
        bad = ReadFrame(scene, cull_view, frame_view, in->facts, seen);
        if (in->compare) in->engine_order = ShadowLive::ReadEngineSelection(cull_view);
    });
    {
        const std::scoped_lock lock{s.m};
        if (read && !bad) in->state = Input::State::Pending, s.to_plan.push_back(in), ++s.published;
        else in->state = Input::State::Planned, in->why = read ? "the frame's facts: " + bad->detail : "the frame cannot be read";
    }
    s.wanted.notify_one();
    s.publish.Add(Since(t));
}
bool Begin(u64 rd, u64 frame_view) {
    OwnState& s = S();
    Release(), s.comparing = false, s.ready = nullptr;
    const Mode mode = s.mode.load(std::memory_order_relaxed);
    if (mode == Mode::Off || !Open()) return false;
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
    std::string why = FindTargets(rd, s.targets);
    if (why.empty()) {
        const std::scoped_lock lock{s.m};
        s.width = s.targets.width, s.height = s.targets.height;
    }
    if (why.empty() && Core::Vkb::Aa::Running()) why = "anti-aliasing shifts the pass below a texel, which ours does not do yet";
    if (why.empty() && s.current == nullptr) why = "the frame was not published";
    if (why.empty()) why = s.current->why;
    if (why.empty() && (s.current->plan->targets.width != s.targets.width || s.current->plan->targets.height != s.targets.height)) why = "planned for targets of another size";
    if (why.empty()) why = FindSamplers(rd, s.samplers_depth, s.samplers_colour);
    const bool compare = mode == Mode::Check && why.empty() && s.current->compare;
    if (why.empty() && mode == Mode::Own) {
        const auto r = Clock::now();
        why = StepRings(*s.current->plan), s.rings.Add(Since(r));
        if (why.empty()) why = MakeDrawJob(s.current->plan);
    }
    if (compare) {
        for (Copies* c : {&CT().cleared, &CT().work}) if (const char* no = c->Make(s.targets); no != nullptr) why = no;
    }
    if (!why.empty()) Refuse(why);
    s.comparing = compare && why.empty();
    const bool ours = mode == Mode::Own && why.empty();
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
    Release();
}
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
Counted Draw() {
    OwnState& s = S();
    const Counted c{s.current->plan->draws, s.current->plan->triangles};
    Core::Vkb::Graphics::FlushBatch();
    VStream::Enqueue(std::move(s.ready));
    ++s.drawn;
    Release();
    return c;
}
} // namespace Core::GeometryOwn
