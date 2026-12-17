// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"
#include "scene_replay/recorder.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <thread>
#include <fmt/format.h>
#include <vulkan/vulkan_format_traits.hpp>
#include "common/thread.h"
#include "native/native_draw.h"
#include "native/native_vkb.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_shader_dump.h"
#include "native/native_vkb_stream.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
#include "scene_replay/draw_tap.h"

namespace Core::SceneCapture {
namespace VStream = Core::Vkb::Stream;
using namespace replay;
namespace {
using Clock = std::chrono::steady_clock;
double Ms(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}
constexpr u32 SweepThreads = 4;
constexpr u64 ExtraBytes = 192u << 20; ///< of the things wanted once, with one frame
/// The engine's memory: its module with data, and the pool every allocation of the game lies in
std::vector<Range> GuestRanges() {
    auto r = ReadableRanges(0x8'0000'0000ull, 0x8'4000'0000ull);
    const auto pool = ReadableRanges(0x10'0000'0000ull, 0x20'0000'0000ull);
    r.insert(r.end(), pool.begin(), pool.end());
    return r;
}
struct TextureCopy {
    u64 view{};
    Core::Vkb::ViewImage image;
    u64 at{}, bytes{};
    std::vector<vk::BufferImageCopy> regions; ///< none: not copied
    bool kept{};                              ///< not copied because an earlier copy has the same stamp and handle
};
/// What says that a resource is still the one copied before
struct Label {
    u64 id{}, stamp{}, handle{};
    bool operator==(const Label&) const = default;
};
Label LabelOf(const Core::Vkb::ContentFacts& c) {
    return {static_cast<u64>(c.id), static_cast<u64>(c.stamp), static_cast<u64>(c.handle)};
}
std::atomic<u64> g_order{0}; ///< kept dispatches so far in stream order (counted where the stream prepares its jobs: one thread, in order)
struct Tapped {
    u64 hash{};
    u32 x{}, y{}, z{};
    bool async{};
    std::vector<TapBinding> bindings;
    std::vector<std::pair<u64, u64>> at; ///< place in the host buffer, bytes
};
struct Flight {
    std::shared_ptr<Frame> frame;     ///< a frame's copies ...
    std::unique_ptr<Tapped> dispatch; ///< ... or one dispatch's
    std::atomic<u64> order{0};        ///< a dispatch's number; a frame's: of the last one before it
    Wanted wanted;
    std::vector<Core::Vkb::ContentFacts> facts; ///< buffers, then textures, as the job found them
    std::vector<u64> buffer_at;                 ///< in the host buffer (~0: not there)
    std::vector<bool> on_device;
    std::vector<TextureCopy> textures;
    TextureCopy reference;
    std::string snapshot;             ///< named: not the frame's last copies but targets on the way
    std::vector<TextureCopy> targets; ///< the snapshot's
    render::gpu::HostBuffer host;
    std::atomic<u64> value{0};
    std::atomic<bool> recorded{false};
};
/// Where each subresource of a view goes, one after another
bool Layout(TextureCopy& t, u64& used, bool depth, bool stencil = false) {
    const auto& v = t.image;
    const vk::Format f = v.format;
    const u32 block = depth ? 4 : vk::blockSize(f);
    const auto extent = depth ? std::array<u8, 3>{1, 1, 1} : vk::blockExtent(f);
    if (!v.image || block == 0 || v.samples != 1 || v.type == vk::ImageType::e3D) return false;
    t.at = used = (used + 63) & ~u64{63};
    for (u32 l = 0; l < v.range.layerCount; ++l) {
        for (u32 m = 0; m < (depth ? 1u : v.range.levelCount); ++m) {
            const u32 w = std::max(v.width >> m, 1u), h = std::max(v.height >> m, 1u);
            t.regions.push_back({.bufferOffset = used, .imageSubresource = {depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor, v.range.baseMipLevel + m, v.range.baseArrayLayer + l, 1}, .imageExtent = {w, h, 1}});
            used += u64{(w + extent[0] - 1) / extent[0]} * ((h + extent[1] - 1) / extent[1]) * block;
            used = (used + 15) & ~u64{15}; // (a block's size, and 4)
        }
        if (depth) break;
    }
    if (depth && stencil && v.has_stencil) {
        t.regions.push_back({.bufferOffset = used, .imageSubresource = {vk::ImageAspectFlagBits::eStencil, v.range.baseMipLevel, v.range.baseArrayLayer, 1}, .imageExtent = {v.width, v.height, 1}});
        used += u64{v.width} * v.height;
    }
    t.bytes = used - t.at;
    return true;
}
/// The host may read, and whatever writes next waits for our reads (the stream's own tracking does not know them)
void Behind(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 after{.srcStageMask = vk::PipelineStageFlagBits2::eTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                   .dstStageMask = vk::PipelineStageFlagBits2::eHost | vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eHostRead};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
}
struct CopyJob final : VStream::Job {
    std::shared_ptr<Flight> f;
    bool prepared{};
    std::vector<Core::Vkb::BufferWindow> windows;
    void Prepare() override {
        prepared = true;
        f->order = g_order.load(std::memory_order_relaxed);
        std::vector<Core::Vkb::ContentAsk> asks;
        for (const auto& b : f->wanted.buffers) asks.push_back({.address = b.address, .size = b.bytes});
        for (const auto& t : f->textures) asks.push_back({.view = t.view});
        f->facts.resize(asks.size());
        Core::Vkb::PeekContents(asks, f->facts);
        windows.resize(f->wanted.buffers.size()), f->on_device.resize(windows.size());
        for (std::size_t i = 0; i < windows.size(); ++i) {
            const auto& b = f->wanted.buffers[i];
            if (f->buffer_at[i] == ~0ull) continue;
            if (!Core::Vkb::FindBuffer(b.address, b.bytes, windows[i]) || !windows[i].buffer) f->buffer_at[i] = ~0ull;
            f->on_device[i] = windows[i].device;
        }
    }
    void Run(vk::CommandBuffer cmd) override {
        if (!prepared) Prepare();
        VStream::BreakPass(cmd);
        std::vector<VStream::Use> uses;
        for (std::size_t i = 0; i < windows.size(); ++i) if (f->buffer_at[i] != ~0ull) uses.push_back(VStream::BufferUse(windows[i].buffer, windows[i].offset, f->wanted.buffers[i].bytes, false));
        for (const auto& t : f->textures) if (!t.regions.empty()) uses.push_back(VStream::ImageUse(t.image.image, false));
        if (!f->reference.regions.empty()) uses.push_back(VStream::ImageUse(f->reference.image.image, false));
        for (const auto& t : f->targets) if (!t.regions.empty()) uses.push_back(VStream::ImageUse(t.image.image, false));
        (void)VStream::Hazard(cmd, uses);
        const vk::MemoryBarrier2 before{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        for (std::size_t i = 0; i < windows.size(); ++i) {
            if (f->buffer_at[i] != ~0ull) cmd.copyBuffer(windows[i].buffer, f->host.Handle(), vk::BufferCopy{.srcOffset = windows[i].offset, .dstOffset = f->buffer_at[i], .size = f->wanted.buffers[i].bytes});
        }
        for (const auto& t : f->textures) if (!t.regions.empty()) cmd.copyImageToBuffer(t.image.image, vk::ImageLayout::eGeneral, f->host.Handle(), t.regions);
        if (!f->reference.regions.empty()) cmd.copyImageToBuffer(f->reference.image.image, vk::ImageLayout::eGeneral, f->host.Handle(), f->reference.regions);
        for (const auto& t : f->targets) if (!t.regions.empty()) cmd.copyImageToBuffer(t.image.image, vk::ImageLayout::eGeneral, f->host.Handle(), t.regions);
        Behind(cmd);
        f->value.store(VStream::RecordingValue(), std::memory_order_release);
        f->recorded.store(true, std::memory_order_release);
    }
};
struct MarkJob final : VStream::Job {
    std::shared_ptr<Flight> f;
    void Prepare() override { f->order = g_order.fetch_add(1, std::memory_order_relaxed) + 1; }
    void Run(vk::CommandBuffer) override {}
};
json FormatFacts(const TextureCopy& t) {
    const auto& v = t.image;
    json regions = json::array();
    for (const auto& r : t.regions) regions.push_back({r.bufferOffset - t.at, r.imageSubresource.mipLevel - v.range.baseMipLevel, r.imageSubresource.baseArrayLayer - v.range.baseArrayLayer, r.imageExtent.width, r.imageExtent.height});
    const auto c = v.components;
    return {{"format", static_cast<u32>(v.format)}, {"view_format", static_cast<u32>(v.view_format)}, {"channels", {static_cast<u32>(c.r), static_cast<u32>(c.g), static_cast<u32>(c.b), static_cast<u32>(c.a)}},
            {"size", {v.width, v.height, v.range.levelCount, v.range.layerCount}}, {"parts", regions}};
}
} // namespace

struct Recorder::State {
    std::string folder;
    PieceWriter pieces;
    std::FILE* frames{};
    std::mutex m;
    std::condition_variable wake;
    std::deque<std::shared_ptr<Flight>> flying; ///< (m)
    bool thread{}, ending{};
    json about;
    Sweep sweep;
    std::mutex sweeping;
    u64 sweeps{}; ///< (sweeping)
    std::atomic<u32> base{0}; ///< 0 not begun, 1 on its way, 2 there
    json base_facts;
    std::FILE* dispatches{};
    std::vector<u64> tapped;             ///< (m) programs
    u64 tap_most_read{~0ull};            ///< (m)
    std::atomic<u64> tap_bytes{0};       ///< in copies on their way
    u64 taps{}, taps_left{};             ///< (m)
    void Fly(std::shared_ptr<Flight> f); ///< (m)
    void WriteDispatch(Flight& f);
    u64 written{}, given_up{};
    std::unordered_map<u64, Label> asked;                       ///< (copying) texture view -> its label when a copy was last asked for
    std::set<std::pair<u64, u64>> had_buffers, waiting_buffers; ///< (copying)
    std::set<u64> had_textures, waiting_textures;               ///< (copying)
    std::mutex copying;
    std::unordered_map<u64, std::pair<Label, json>> copied;     ///< the writing thread: the last copy as it was written down
    u64 stale{};                                                ///< the writing thread: textures whose label changed between the asking and the copy
    void Line(const json& j) { // (m)
        const std::string t = j.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
        if (frames != nullptr) std::fwrite(t.data(), 1, t.size(), frames), std::fflush(frames);
    }
    void Write(Flight& f);
    void Main();
    void Close();
};
Recorder& Recorder::Instance() {
    static Recorder* r = new Recorder;
    return *r;
}
Recorder::Recorder() : s_(new State) {
    s_->sweep.in_place = [](u64 address, u64 bytes, u8* to) {
        struct Copy { u64 address, bytes; u8* to; } c{address, bytes, to};
        return NativeDraw::GuardedCall([](void* p) { const auto& x = *static_cast<Copy*>(p); std::memcpy(x.to, reinterpret_cast<const void*>(x.address), x.bytes); }, &c);
    };
    if (On()) Core::Vkb::TrackContents(); // (stamps: else every resource looks unchanged for ever)
    const char* const folder = std::getenv(On() ? "TLG_SCENE_CAPTURE" : "TLG_WET_CENSUS"); // (without frames: the census of the wetness pass, wetness/live.h)
    s_->folder = folder != nullptr ? folder : "";
    std::error_code ignored;
    std::filesystem::create_directories(s_->folder, ignored);
    if (!s_->pieces.Open(s_->folder + "/pieces", 4)) s_->base_facts["failed"] = "the piece file could not be made (a capture is there already?)";
    else s_->frames = std::fopen((s_->folder + "/frames.jsonl").c_str(), "wx"), s_->dispatches = std::fopen((s_->folder + "/dispatches.jsonl").c_str(), "wx");
}
void Recorder::PrepareBase() {
    u32 none = 0;
    if (s_->frames == nullptr || !s_->base.compare_exchange_strong(none, 1)) return;
    std::thread([s = s_] {
        Common::SetCurrentThreadName("SceneCapture");
        const std::scoped_lock lock{s->sweeping};
        const auto t = Clock::now();
        const auto ranges = GuestRanges();
        const auto runs = s->sweep.Take(ranges, s->pieces, 2);
        json r = json::array();
        for (const Range& x : ranges) r.push_back({x.from, x.to});
        s->base_facts = {{"ranges", r}, {"runs", s->pieces.Put(Pack(runs)).Text()}, {"pages_held", s->sweep.Last().held}, {"unreadable", s->sweep.Last().unreadable}, {"ms", Ms(t)}};
        s->base.store(2, std::memory_order_release);
    }).detach();
}
bool Recorder::BaseReady() const {
    return s_->base.load(std::memory_order_acquire) == 2;
}
void Recorder::TakeMemory(Frame& f, const char* name) {
    const std::scoped_lock lock{s_->sweeping};
    const auto t = Clock::now();
    const auto runs = s_->sweep.Take(GuestRanges(), s_->pieces, SweepThreads);
    f.line[name] = {{"order", ++s_->sweeps}, {"runs", s_->pieces.Put(Pack(runs)).Text()}, {"pages_changed", s_->sweep.Last().changed}, {"pages_held", s_->sweep.Last().held}, {"unreadable", s_->sweep.Last().unreadable}, {"ms", Ms(t)}};
}
void Recorder::KeepMoment(Frame& f, const char* name, TracedMemory& memory) {
    const std::size_t pages = memory.Pages();
    f.line["moments"].push_back({{"name", name}, {"runs", s_->pieces.Put(Pack(memory.Keep(s_->pieces))).Text()}, {"pages", pages}});
}
void Recorder::GiveUp(std::shared_ptr<Frame> f, const std::string& why) {
    const std::scoped_lock lock{s_->m};
    ++s_->given_up;
    json j{{"n", f->line.value("n", 0ull)}, {"given_up", why}};
    for (const char* k : {"memory", "memory_batches", "memory_pass"}) if (f->line.contains(k)) j[k] = f->line[k]; // (the later frames' changes build on this one's)
    if (f->line.contains("pass")) j["pass"] = f->line["pass"];
    s_->Line(j);
}
std::string Recorder::Keep(const void* bytes, u64 size) {
    return s_->pieces.Put(std::span<const u8>{static_cast<const u8*>(bytes), size}).Text();
}
std::string Recorder::Snapshot(std::shared_ptr<Frame> frame, const char* name, std::span<const u64> views) {
    if (!Core::Vkb::Device::Ready()) return "no device";
    auto f = std::make_shared<Flight>();
    f->frame = std::move(frame), f->snapshot = name;
    u64 used = 0;
    for (const u64 view : views) {
        TextureCopy t{.view = view};
        if (view != 0 && Core::Vkb::ViewImageFor(view, t.image)) {
            vk::ImageView ignored{};
            if (!t.image.is_depth) (void)Core::Vkb::ViewForCompute(view, vk::ImageViewType::e2D, vk::CommandBuffer{}, ignored); // (brought to the general layout)
            (void)Layout(t, used, t.image.is_depth, true);
        }
        f->targets.push_back(std::move(t));
    }
    if (!f->host.Make(Core::Vkb::Device::Instance().GetAllocator(), std::max<u64>(used, 64), render::gpu::HostBuffer::For::Reading)) return "no memory for the copies";
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    auto job = std::make_unique<CopyJob>();
    job->work = VStream::Work::Other, job->no_prerecord = true, job->f = f;
    VStream::Enqueue(std::move(job));
    const std::scoped_lock lock{s_->m};
    s_->Fly(std::move(f));
    return {};
}
std::string Recorder::Finish(std::shared_ptr<Frame> frame, Wanted wanted) {
    if (!Core::Vkb::Device::Ready()) return "no device";
    auto f = std::make_shared<Flight>();
    f->frame = std::move(frame), f->wanted = std::move(wanted);
    u64 used = 0;
    {
        const std::scoped_lock lock{s_->copying};
        Wanted& w = f->wanted;
        for (const auto& b : w.buffers) s_->had_buffers.emplace(b.address, b.bytes), s_->waiting_buffers.erase({b.address, b.bytes});
        for (const u64 t : w.textures) s_->had_textures.insert(t), s_->waiting_textures.erase(t);
        for (const auto& b : w.once_buffers) if (s_->had_buffers.emplace(b.address, b.bytes).second) s_->waiting_buffers.emplace(b.address, b.bytes);
        for (const u64 t : w.once_textures) if (s_->had_textures.insert(t).second) s_->waiting_textures.insert(t);
        u64 extra = 0;
        while (!s_->waiting_buffers.empty() && extra < ExtraBytes) {
            const auto [address, bytes] = *s_->waiting_buffers.begin();
            s_->waiting_buffers.erase(s_->waiting_buffers.begin());
            w.buffers.push_back({address, bytes}), extra += bytes;
        }
        for (const auto& b : w.buffers) f->buffer_at.push_back(b.bytes != 0 ? used : ~0ull), used += (b.bytes + 63) & ~u64{63};
        const auto add = [&](u64 view) {
            TextureCopy t{.view = view};
            vk::ImageView ignored{};
            if (Core::Vkb::ViewImageFor(view, t.image) && Core::Vkb::ViewForCompute(view, vk::ImageViewType::e2D, vk::CommandBuffer{}, ignored)) { // (brought to the general layout)
                const Core::Vkb::ContentAsk ask{.view = view};
                Core::Vkb::ContentFacts now{};
                Core::Vkb::PeekContents({&ask, 1}, {&now, 1});
                const auto [it, fresh] = s_->asked.try_emplace(view, LabelOf(now));
                t.kept = !fresh && it->second == LabelOf(now) && !w.all_textures;
                it->second = LabelOf(now);
                if (!t.kept) (void)Layout(t, used, t.image.is_depth);
            }
            f->textures.push_back(std::move(t));
        };
        for (const u64 view : w.textures) add(view);
        while (!s_->waiting_textures.empty() && extra < ExtraBytes) {
            const u64 view = *s_->waiting_textures.begin(), before = used;
            s_->waiting_textures.erase(s_->waiting_textures.begin());
            add(view), extra += used - before;
        }
    }
    if (f->wanted.reference_view != 0 && (!Core::Vkb::ViewImageFor(f->wanted.reference_view, f->reference.image) || !f->reference.image.is_depth || !Layout(f->reference, used, true))) return "the reference is not a depth target";
    const VkbVulkan::Instance& device = Core::Vkb::Device::Instance();
    if (!f->host.Make(device.GetAllocator(), std::max<u64>(used, 64), render::gpu::HostBuffer::For::Reading)) return "no memory for the copies";
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    auto job = std::make_unique<CopyJob>();
    job->work = VStream::Work::Other, job->no_prerecord = true, job->f = f;
    VStream::Enqueue(std::move(job));
    {
        const std::scoped_lock lock{s_->m};
        s_->Fly(std::move(f));
    }
    return {};
}
void Recorder::State::Fly(std::shared_ptr<Flight> f) {
    flying.push_back(std::move(f));
    if (!thread) thread = true, std::thread([this] { Main(); }).detach();
    wake.notify_one();
}
std::atomic<bool> g_tapping{false};
void Recorder::Tap(std::span<const u64> programs, u64 most_read) {
    const std::scoped_lock lock{s_->m};
    s_->tap_most_read = most_read;
    s_->tapped.assign(programs.begin(), programs.end());
    g_tapping.store(!programs.empty() && s_->frames != nullptr && !s_->ending, std::memory_order_release);
}
TapCopy TapDispatch(u64 hash, u32 x, u32 y, u32 z, bool async, std::span<const TapBinding> bindings, std::span<const vk::DescriptorBufferInfo> infos) {
    Recorder::State& s = *Recorder::Instance().s_;
    const std::scoped_lock lock{s.m};
    if (s.ending || std::find(s.tapped.begin(), s.tapped.end(), hash) == s.tapped.end()) return {};
    auto f = std::make_shared<Flight>();
    f->dispatch = std::make_unique<Tapped>(Tapped{hash, x, y, z, async, {bindings.begin(), bindings.end()}, {}});
    u64 used = 0;
    for (std::size_t i = 0; i < infos.size(); ++i) {
        const u64 skip = i < bindings.size() ? bindings[i].offset : 0;
        u64 n = infos[i].range != VK_WHOLE_SIZE && infos[i].range > skip ? infos[i].range - skip : 0;
        if (n > s.tap_most_read && !(i < bindings.size() && bindings[i].written)) n = 0;
        f->dispatch->at.emplace_back(used, n & ~u64{3}), used += (n + 63) & ~u64{63};
    }
    if (used == 0 || s.tap_bytes.load(std::memory_order_relaxed) + used > (u64{1536} << 20) || !f->host.Make(Core::Vkb::Device::Instance().GetAllocator(), used, render::gpu::HostBuffer::For::Reading)) {
        ++s.taps_left;
        return {};
    }
    s.tap_bytes.fetch_add(used, std::memory_order_relaxed), ++s.taps;
    s.Fly(f);
    return {[f](vk::CommandBuffer cmd, std::span<const vk::DescriptorBufferInfo> now) {
        const vk::MemoryBarrier2 before{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        for (std::size_t i = 0; i < now.size() && i < f->dispatch->at.size(); ++i) {
            const auto [at, bytes] = f->dispatch->at[i];
            if (bytes != 0) cmd.copyBuffer(now[i].buffer, f->host.Handle(), vk::BufferCopy{.srcOffset = now[i].offset + (i < f->dispatch->bindings.size() ? f->dispatch->bindings[i].offset : 0), .dstOffset = at, .size = bytes});
        }
        Behind(cmd);
        f->value.store(VStream::RecordingValue(), std::memory_order_release);
        f->recorded.store(true, std::memory_order_release);
    }, [f] {
        auto job = std::make_unique<MarkJob>();
        job->work = VStream::Work::Other, job->f = f;
        VStream::Enqueue(std::move(job));
    }};
}
void Recorder::State::WriteDispatch(Flight& f) {
    const Tapped& d = *f.dispatch;
    json bindings = json::array();
    for (std::size_t i = 0; i < d.at.size(); ++i) {
        const auto [at, bytes] = d.at[i];
        const TapBinding b = i < d.bindings.size() ? d.bindings[i] : TapBinding{};
        bindings.push_back({b.address, bytes, b.written, bytes != 0 ? pieces.Put(std::span<const u8>{f.host.As<const u8>() + at, bytes}).Text() : ""});
    }
    const std::string t = json{{"order", f.order.load()}, {"program", fmt::format("{:016x}", d.hash)}, {"groups", {d.x, d.y, d.z}}, {"async", d.async}, {"bindings", std::move(bindings)}}.dump() + "\n";
    if (dispatches != nullptr) std::fwrite(t.data(), 1, t.size(), dispatches);
    tap_bytes.fetch_sub(f.host.Bytes(), std::memory_order_relaxed);
}
void Recorder::End(json about) {
    const std::scoped_lock lock{s_->m};
    if (s_->ending || s_->frames == nullptr) return;
    g_tapping.store(false, std::memory_order_release);
    s_->ending = true, s_->about = std::move(about);
    if (!s_->thread) s_->thread = true, std::thread([s = s_] { s->Main(); }).detach();
    s_->wake.notify_one();
}
void Recorder::State::Main() {
    Common::SetCurrentThreadName("SceneCaptureOut");
    for (;;) {
        std::shared_ptr<Flight> f;
        {
            std::unique_lock lock{m};
            wake.wait(lock, [&] { return !flying.empty() || ending; });
            if (flying.empty()) break;
            f = flying.front();
        }
        bool done = false;
        for (u32 i = 0; i < 2000 && !done; ++i) { // (20 s)
            done = f->recorded.load(std::memory_order_acquire) && VStream::CompletedValue() >= f->value.load(std::memory_order_acquire) && (f->frame != nullptr || f->order.load() != 0);
            if (!done) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (done && f->dispatch != nullptr) {
            WriteDispatch(*f);
        } else if (done) {
            Write(*f);
        } else {
            const std::scoped_lock lock{m};
json j{{"n", f->frame != nullptr ? f->frame->line.value("n", 0ull) : ~0ull}, {"given_up", f->frame != nullptr ? "the copies were not done after 20 s" : "a dispatch's copies were not done after 20 s"}};
            if (f->frame != nullptr) for (const char* k : {"memory", "memory_batches", "memory_pass", "pass"}) if (f->frame->line.contains(k) && f->snapshot.empty()) j[k] = f->frame->line[k];
            ++given_up, Line(j);
            new std::shared_ptr<Flight>(f); // (the device may still write into it: never freed)
        }
        const std::scoped_lock lock{m};
        flying.pop_front();
    }
    Close();
}
void Recorder::State::Write(Flight& f) {
    const u8* host = f.host.As<const u8>();
    if (!f.snapshot.empty()) {
        json list = json::array();
        for (const TextureCopy& t : f.targets) {
            json j = t.regions.empty() ? json{{"piece", ""}} : FormatFacts(t);
            if (!t.regions.empty()) j["piece"] = pieces.Put(std::span<const u8>{host + t.at, t.bytes}).Text();
            j["view"] = t.view, j["depth"] = t.image.is_depth, j["stencil"] = t.image.is_depth && t.image.has_stencil;
            list.push_back(std::move(j));
        }
        f.frame->snapshots[f.snapshot] = std::move(list);
        return;
    }
    json buffers = json::array(), textures = json::array(), texts = json::object();
    for (std::size_t i = 0; i < f.wanted.buffers.size(); ++i) {
        const auto& b = f.wanted.buffers[i];
        const auto& c = f.facts[i];
        const std::string name = f.buffer_at[i] != ~0ull ? pieces.Put(std::span<const u8>{host + f.buffer_at[i], b.bytes}).Text() : "";
        buffers.push_back({b.address, b.bytes, name, f.on_device[i], c.id, c.stamp, c.handle, c.offset, c.watchable});
    }
    for (std::size_t i = 0; i < f.textures.size(); ++i) {
        const TextureCopy& t = f.textures[i];
        const auto& c = f.facts[f.wanted.buffers.size() + i];
        json j;
        if (t.kept) { // (the earlier copy, if it is still what the job found; else it is said to be missing)
            const auto it = copied.find(t.view);
            const bool same = it != copied.end() && it->second.first == LabelOf(c);
            j = same ? it->second.second : json{{"piece", ""}, {"stale", true}};
            j["view"] = t.view, j["kept"] = true, stale += !same;
        } else {
            j = FormatFacts(t);
            j["view"] = t.view, j["piece"] = t.regions.empty() ? "" : pieces.Put(std::span<const u8>{host + t.at, t.bytes}).Text();
            if (!t.regions.empty()) copied[t.view] = {LabelOf(c), j};
        }
        j["content"] = {c.id, c.stamp, c.handle, c.watchable};
        textures.push_back(std::move(j));
    }
    json& line = f.frame->line;
    line["device"] = {{"buffers", std::move(buffers)}, {"textures", std::move(textures)}, {"bytes", f.host.Bytes()}, {"dispatches_before", f.order.load()}};
    if (!f.reference.regions.empty()) {
        const auto& v = f.reference.image;
        line["reference"] = {{"piece", pieces.Put(std::span<const u8>{host + f.reference.at, u64{v.width} * v.height * 4}).Text()}, {"size", {v.width, v.height}}, {"format", static_cast<u32>(v.format)}};
    }
    for (const auto& [name, text] : f.frame->texts) texts[name] = pieces.Put(std::span<const u8>{reinterpret_cast<const u8*>(text.data()), text.size()}).Text();
    line["texts"] = std::move(texts);
    if (!f.frame->snapshots.is_null()) line["snapshots"] = std::move(f.frame->snapshots);
    const bool good = pieces.Flush();
    const std::scoped_lock lock{m};
    if (good) ++written, Line(line);
    else ++given_up, Line({{"n", line.value("n", 0ull)}, {"given_up", "the piece file could not be written"}});
}
void Recorder::State::Close() {
    json programs = json::array();
    static constexpr const char* stages[] = {"vertex", "pixel", "compute", "async_compute"};
    Core::Vkb::ShaderDump::Each([&](Core::Vkb::ShaderDump::Stage stage, u64 hash, std::span<const u32> spv, std::span<const u32> gcn) {
        const auto keep = [&](std::span<const u32> w) { return pieces.Put(std::span<const u8>{reinterpret_cast<const u8*>(w.data()), w.size_bytes()}).Text(); };
        programs.push_back({stages[static_cast<std::size_t>(stage)], fmt::format("{:016x}", hash), keep(spv), keep(gcn)});
    });
    const std::string list = programs.dump(), library = ProgramLibrary().dump();
    json j = std::move(about);
    j["version"] = 1, j["image_base"] = NativeDraw::ImageBase(), j["base"] = base_facts, j["frames"] = written, j["given_up"] = given_up;
    j["left_over"] = {{"buffers", waiting_buffers.size()}, {"textures", waiting_textures.size()}, {"stale_textures", stale}}; // (nobody asks any more)
    std::ifstream status{"/proc/self/status"}; // (a page swapped out counts as not held: memory.h Sweep)
    for (std::string l; std::getline(status, l);) if (l.starts_with("VmSwap:")) j["swapped"] = l.substr(7);
    j["programs"] = {{"piece", pieces.Put(std::span<const u8>{reinterpret_cast<const u8*>(list.data()), list.size()}).Text()}, {"modules", programs.size()}};
    j["library"] = {{"piece", pieces.Put(std::span<const u8>{reinterpret_cast<const u8*>(library.data()), library.size()}).Text()}};
    const auto p = Core::Vkb::Device::Instance().GetPhysicalDevice().getProperties();
    j["device"] = {{"name", std::string{p.deviceName.data()}}, {"driver", p.driverVersion}, {"storage_alignment", p.limits.minStorageBufferOffsetAlignment}};
    j["dispatches"] = {{"kept", taps}, {"left_out", taps_left}};
    if (dispatches != nullptr) std::fclose(dispatches), dispatches = nullptr;
    const bool good = pieces.Close();
    const auto n = pieces.Now();
    j["storage"] = {{"asked_bytes", n.put_bytes}, {"asked", n.puts}, {"pieces", n.pieces}, {"piece_bytes", n.piece_bytes}, {"file_bytes", n.file_bytes}};
    if (!good) j["failed"] = "the piece file could not be written";
    std::fclose(frames), frames = nullptr;
    if (std::FILE* f = std::fopen((folder + "/dataset.json").c_str(), "wx"); f != nullptr) {
        const std::string t = j.dump(1) + "\n";
        std::fwrite(t.data(), 1, t.size(), f), std::fclose(f);
    }
    LOG_INFO(Render_Vulkan, "scene capture: {} frames, {} given up, {} MiB", written, given_up, n.file_bytes >> 20);
}
bool On() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_SCENE_CAPTURE");
        return e != nullptr && *e != 0;
    }();
    return on;
}
} // namespace Core::SceneCapture
