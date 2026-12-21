// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"
#include "scene_replay/recorder.h"
#include "frame_passes/particles.h"
#include "frame_passes/post.h"
#include "wetness/live.h"
#include "scene_replay/upload_versions.h"
#include <algorithm>
#include <string_view>
#include <bit>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <fmt/format.h>
#include <vulkan/vulkan_format_traits.hpp>
#include "common/thread.h"
#include "native/native_draw.h"
#include "native/native_vkb.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_pins.h"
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
    // a whole one
    struct Image { TapImage ask; TextureCopy before, after; };
    bool whole{};
    std::vector<Image> images;
    std::vector<std::pair<u64, u64>> written_before; ///< the written buffers', as `at`
    json rest;
    vk::Buffer args;
    u64 args_at{}, args_to{};
    vk::DescriptorBufferInfo particle_source{};
    u64 particle_to{};
    std::string missing; ///< what a replay would lack
};
struct Flight {
    // Recorder owns this ticket through CompletedValue(), including timeout
    // quarantine. This exercises the actual registry without changing release.
    std::shared_ptr<const void> borrowed;
    std::atomic<u64> released{};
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
/// Every part of a view: mips, layers, slices, depth and stencil. Empty: done; else why not
std::string LayoutWhole(TextureCopy& t, u64& used) {
    const auto& v = t.image;
    if (!v.image || v.samples != 1) return "several samples";
    const bool volume = v.type == vk::ImageType::e3D;
    const auto extent = v.is_depth ? std::array<u8, 3>{1, 1, 1} : vk::blockExtent(v.format);
    t.at = used = (used + 63) & ~u64{63};
    const auto part = [&](vk::ImageAspectFlagBits aspect, u64 block) {
        for (u32 l = 0; l < (volume ? 1u : v.range.layerCount); ++l) {
            for (u32 m = 0; m < v.range.levelCount; ++m) {
                const u32 w = std::max(v.width >> m, 1u), h = std::max(v.height >> m, 1u), d = volume ? std::max(v.depth >> m, 1u) : 1u;
                t.regions.push_back({.bufferOffset = used, .imageSubresource = {aspect, v.range.baseMipLevel + m, volume ? 0u : v.range.baseArrayLayer + l, 1}, .imageExtent = {w, h, d}});
                used = (used + u64{(w + extent[0] - 1) / extent[0]} * ((h + extent[1] - 1) / extent[1]) * d * block + 15) & ~u64{15};
            }
        }
    };
    if (v.is_depth) {
        const bool known = v.format == vk::Format::eD32Sfloat || v.format == vk::Format::eD32SfloatS8Uint || v.format == vk::Format::eD16Unorm || v.format == vk::Format::eD16UnormS8Uint;
        if (!known) return "a depth format with no plain copy";
        part(vk::ImageAspectFlagBits::eDepth, v.format == vk::Format::eD16Unorm || v.format == vk::Format::eD16UnormS8Uint ? 2 : 4);
        if (v.has_stencil) part(vk::ImageAspectFlagBits::eStencil, 1);
    } else {
        const u64 block = vk::blockSize(v.format);
        if (block == 0 || block > 16 || !std::has_single_bit(block)) return "a format with no plain copy";
        part(vk::ImageAspectFlagBits::eColor, block);
    }
    t.bytes = used - t.at;
    return {};
}
/// In front of a copy within a job: all writes so far are visible to it
void Before(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &b});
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
json WholeFacts(const TextureCopy& t) { // (parts: offset, aspect, mip and layer within the view, size)
    json j = FormatFacts(t), parts = json::array();
    const auto& v = t.image;
    for (const auto& r : t.regions) parts.push_back({r.bufferOffset - t.at, static_cast<u32>(static_cast<VkImageAspectFlags>(r.imageSubresource.aspectMask)), r.imageSubresource.mipLevel - v.range.baseMipLevel,
                                                     v.type == vk::ImageType::e3D ? 0u : r.imageSubresource.baseArrayLayer - v.range.baseArrayLayer, r.imageExtent.width, r.imageExtent.height, r.imageExtent.depth});
    j["parts"] = std::move(parts), j["dimensions"] = static_cast<u32>(v.type), j["depth"] = v.type == vk::ImageType::e3D ? v.depth : 1u;
    j["aspect"] = static_cast<u32>(static_cast<VkImageAspectFlags>(v.range.aspectMask)), j["texture"] = v.texture_id;
    j["base_mip"]=v.range.baseMipLevel;
    j["base_layer"]=v.range.baseArrayLayer;
    return j;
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
    std::vector<u64> tapped_whole;       ///< (m) programs
    u64 whole{}, whole_missing{};        ///< (m)
    std::map<u64, u64> came;             ///< (m) every program ever asked for whole -> its dispatches that came by meanwhile, kept or not
    struct Lit { std::optional<u64> number; bool seen_to_the_end{}; std::map<u64, u64> came; std::shared_ptr<Frame> mask, forward, leading, sorted, late;
        std::map<std::string,std::shared_ptr<Frame>> references;
        std::map<u64,u64> observed;
     };
    std::vector<Lit> lit;                ///< (m) the same frame by frame (FrameLit); what came by in front of the first or between two bursts is in `came` only
    bool in_frame{}, no_more_whole{}, end_wanted{}; ///< (m) the last of `lit` is the current frame; TapWhole({}) was called; End was, and waits for that frame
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
        if (!w.forward_inputs) for (const auto& b : w.buffers) s_->had_buffers.emplace(b.address, b.bytes), s_->waiting_buffers.erase({b.address, b.bytes});
        if (!w.forward_inputs) for (const u64 t : w.textures) s_->had_textures.insert(t), s_->waiting_textures.erase(t);
        for (const auto& b : w.once_buffers) if (s_->had_buffers.emplace(b.address, b.bytes).second) s_->waiting_buffers.emplace(b.address, b.bytes);
        for (const u64 t : w.once_textures) if (s_->had_textures.insert(t).second) s_->waiting_textures.insert(t);
        u64 extra = 0;
        while (!w.forward_inputs && !s_->waiting_buffers.empty() && extra < ExtraBytes) {
            const auto [address, bytes] = *s_->waiting_buffers.begin();
            s_->waiting_buffers.erase(s_->waiting_buffers.begin());
            w.buffers.push_back({address, bytes}), extra += bytes;
        }
        for (const auto& b : w.buffers) f->buffer_at.push_back(b.bytes != 0 ? used : ~0ull), used += (b.bytes + 63) & ~u64{63};
        const auto add = [&](u64 view) {
            TextureCopy t{.view = view};
            vk::ImageView ignored{};
            const bool found = Core::Vkb::ViewImageFor(view, t.image);
            auto type = vk::ImageViewType::e2D;
            if (found && w.forward_inputs) {
                if (t.image.type == vk::ImageType::e3D) type = vk::ImageViewType::e3D;
                else if (t.image.range.layerCount > 1) type = vk::ImageViewType::e2DArray;
            }
            if (found && Core::Vkb::ViewForCompute(view, type, vk::CommandBuffer{}, ignored)) { // (brought to the general layout)
                const Core::Vkb::ContentAsk ask{.view = view};
                Core::Vkb::ContentFacts now{};
                Core::Vkb::PeekContents({&ask, 1}, {&now, 1});
                if (!w.forward_inputs) {
                    const auto [it, fresh] = s_->asked.try_emplace(view, LabelOf(now));
                    t.kept = !fresh && it->second == LabelOf(now) && !w.all_textures;
                    it->second = LabelOf(now);
                }
                // Forward materials also read volumes. Keep their slices and
                // aspects in the same format as whole dispatch recordings.
                if (w.forward_inputs) {
                    if (!LayoutWhole(t, used).empty()) t.regions.clear();
                } else if (!t.kept) (void)Layout(t, used, t.image.is_depth);
            }
            f->textures.push_back(std::move(t));
        };
        for (const u64 view : w.textures) add(view);
        while (!w.forward_inputs && !s_->waiting_textures.empty() && extra < ExtraBytes) {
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
    g_tapping.store(!(s_->tapped.empty() && s_->tapped_whole.empty()) && s_->frames != nullptr && !s_->ending, std::memory_order_release);
}
bool WholeOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_SCENE_CAPTURE_WHOLE"); return On() && e != nullptr && e[0] == '1'; }();
    return on;
}
bool GroupsOn() {
    static const bool on=[] {
        const auto* p=std::getenv("TLG_SCENE_CAPTURE_GROUPS");
        return WholeOn() && p && std::string_view(p)=="1";
    }();
    return on;
}
// TLG_SCENE_CAPTURE_FUR=1 adds the feather simulation and its previous state
// to the existing whole-dispatch group capture. Never active during play.
static bool FurOn() {
    static const bool on=[] {
        const auto* p=std::getenv("TLG_SCENE_CAPTURE_FUR");
        return GroupsOn() && p && std::string_view(p)=="1";
    }();
    return on;
}
static bool PostOn() {
    static const bool on=[] {
        const auto* p=std::getenv("TLG_SCENE_CAPTURE_POST");
        return GroupsOn() && p && std::string_view(p)=="1";
    }();
    return on;
}
bool EffectsOn() {
    static const bool on=[] {
        const auto* p=std::getenv("TLG_SCENE_CAPTURE_EFFECTS");
        return GroupsOn() && p && std::string_view(p)=="1";
    }();
    return on;
}
void Recorder::TapWhole(std::span<const u64> programs) {
    if (!WholeOn()) return;
    const std::scoped_lock lock{s_->m};
    s_->no_more_whole = programs.empty(); // (FrameLit ends it)
    if (programs.empty()) return;
    s_->tapped_whole.assign(programs.begin(), programs.end());
    for (const u64 p : programs) s_->came.try_emplace(p);
    g_tapping.store(!(s_->tapped.empty() && s_->tapped_whole.empty()) && s_->frames != nullptr && !s_->ending, std::memory_order_release);
}
// Pair both S11 snapshots with the active camera frame. The writer drains
// the ordered copies before Close serializes the frame index.
void Recorder::MaskBoundary(u64 view, u64 attachment, bool before) {
    if (!WholeOn()) return;
    std::shared_ptr<Frame> shot;
    {
        const std::scoped_lock lock{s_->m};
        if (!s_->in_frame || s_->ending || !s_->lit.back().number) return;
        auto& current = s_->lit.back();
        if (!current.mask) {
            current.mask = std::make_shared<Frame>();
            current.mask->line = {{"n", *current.number}, {"view", view}};
        }
        shot = current.mask;
        const char* key = before ? "depth_view" : "mask_view";
        if (!attachment || shot->line.contains(key) || shot->line["view"] != view ||
            (!before && !shot->line.contains("depth_view"))) {
            shot->line["error"] = "missing, duplicate or unpaired S11";
            return;
        }
        shot->line[key] = attachment;
    }
    const std::array<u64, 1> targets{attachment};
    const auto why = Snapshot(shot, before ? "depth" : "mask", targets);
    if (!why.empty()) shot->line["error"] = why;
}
// Save both attachments, in draw order, including the clear. Never
// attribute S18b (or another view of the same target) to this pass.
void Recorder::MaskStep(u64 view,u64 target,u64 depth,u32 slot,bool shade) {
    if (!WholeOn()) return;
    std::shared_ptr<Frame> shot;
    std::string name;
    {
        const std::scoped_lock lock{s_->m};
        if (!s_->in_frame || s_->ending || s_->lit.empty()) return;
        shot=s_->lit.back().mask;
        if (!shot || shot->line.contains("mask_view")) return;
        if (shot->line["view"]!=view || !depth || !target || shot->line["depth_view"]!=depth) {
            shot->line["error"]="unpaired S11 draw";
            return;
        }
        auto& steps=shot->line["steps"];
        name="step"+std::to_string(steps.size());
        steps.push_back({{"slot",slot},{"shade",shade},{"name",name}});
    }
    const std::array<u64,2> targets{target,depth};
    const auto why=Snapshot(shot,name.c_str(),targets);
    if (!why.empty()) shot->line["error"]=why;
}
// The same camera can have two depth views of a single image. Save both
// boundaries separately so a change of attachment cannot masquerade as a write.
bool Recorder::ForwardBoundary(u64 view, const char* name, std::span<const u64> targets) {
    if (!WholeOn()) return false;
    std::shared_ptr<Frame> shot;
    {
        const std::scoped_lock lock{s_->m};
        if (!s_->in_frame || s_->ending || s_->lit.empty() || !s_->lit.back().number) return false;
        auto& current=s_->lit.back();
        if (!current.forward) {
            current.forward=std::make_shared<Frame>();
            current.forward->line={{"n",*current.number},{"view",view},{"steps",json::array()}};
        }
        shot=current.forward;
        auto& steps=shot->line["steps"];
        static constexpr const char* order[]={"before700","after700","before760","after760"};
        if (!current.mask || current.mask->line.value("view",0ull)!=view ||
            !view || shot->line["view"]!=view || steps.size()>=4 ||
            std::string_view{name}!=order[steps.size()] || targets.size()!=7 ||
            std::find(targets.begin(),targets.end(),0)!=targets.end()) {
            shot->line["error"]="incomplete, duplicate or unpaired S16";
            return false;
        }
        steps.push_back(name);
    }
    Core::Vkb::Graphics::FlushBatch();
    const auto why=Snapshot(shot,name,targets);
    if (!why.empty()) shot->line["error"]=why;
    return why.empty();
}

// Keep draw evidence separate from all published data used to derive the plan.
// Its final copy follows the list in stream order. The writer attaches it to
// this camera only, without adding a frame to frames.jsonl.
void Recorder::ForwardInputs(u64 view,bool second,json reference,Wanted inputs) {
    auto evidence=std::make_shared<Frame>();
    {
        const std::scoped_lock lock{s_->m};
        if (!s_->in_frame || s_->ending || s_->lit.empty()) return;
        auto& current=s_->lit.back();
        auto& slot=second ? current.sorted : current.leading;
        if (!current.forward || !current.number ||
            current.forward->line.at("view")!=view || current.forward->line.contains("error")) return;
        const auto& steps=current.forward->line.at("steps");
        if (slot || steps.size()!=(second ? 4u : 2u) || steps.back()!=(second ? "after760" : "after700")) {
            current.forward->line["error"]="S16 inputs at wrong boundary";
            return;
        }
        evidence->line={{"n",*current.number},{"view",view},{"list",second ? "760" : "700"},{"reference",std::move(reference)}};
        slot=evidence;
    }
    inputs.forward_inputs=true;
    inputs.all_textures=true;
    if (const auto why=Finish(evidence,std::move(inputs)); !why.empty()) evidence->line["error"]=why;
}

void Recorder::FrameLit(std::optional<u64> number) {
    if (!WholeOn()) return;
    const std::scoped_lock lock{s_->m};
    State& s = *s_;
    if (s.in_frame && !s.ending) s.lit.back().seen_to_the_end = true;
    s.in_frame = false;
    if (s.tapped_whole.empty() || s.ending) return;
    if (s.no_more_whole && !number) {
        s.tapped_whole.clear(), s.no_more_whole = false;
        g_tapping.store(!s.tapped.empty() && s.frames != nullptr, std::memory_order_release);
        if (s.end_wanted) s.ending = true, g_tapping.store(false, std::memory_order_release), s.wake.notify_one();
        return;
    }
    s.lit.push_back({.number = number}), s.in_frame = true;
}
bool Recorder::LateBoundary(u64 view,const char* name,u64 target,u32 mode) {
    std::shared_ptr<Frame> shot;
    {
        const std::scoped_lock lock{s_->m};
        if(!s_->in_frame || s_->ending || !s_->lit.back().number) return false;
        auto& current=s_->lit.back();
        if(!current.late) {
            current.late=std::make_shared<Frame>();
            current.late->line={{"n",*current.number},{"view",view},{"steps",json::array()}};
        }
        shot=current.late;
        if(!view || !current.mask || current.mask->line.value("view",0ull)!=view ||
           shot->line.at("view")!=view || shot->line["targets"].contains(name)) {
            shot->line["error"]="unpaired or duplicate late boundary";
            return false;
        }
        shot->line["steps"].push_back(name);
        shot->line["targets"][name]=target;
        shot->line["modes"][name]=mode;
    }
    if(!target) return false;
    Core::Vkb::Graphics::FlushBatch();
    const auto why=Snapshot(shot,name,std::span<const u64>{&target,1});
    if(!why.empty()) shot->line["error"]=why;
    return why.empty();
}
void Recorder::LateInputs(u64 view,const char* name,json reference,Wanted inputs) {
    auto evidence=std::make_shared<Frame>();
    {
        const std::scoped_lock lock{s_->m};
        if(!s_->in_frame || s_->ending || !s_->lit.back().number) return;
        auto& current=s_->lit.back();
        if(!current.late || current.late->line.at("view")!=view ||
           current.late->line.at("steps").back()!=name ||
           !current.references.emplace(name,evidence).second) {
            if(current.late) current.late->line["error"]="late draw pairing";
            return;
        }
        evidence->line={{"n",*current.number},{"view",view},{"reference",std::move(reference)}};
    }
    inputs.forward_inputs=inputs.all_textures=true;
    if(const auto why=Finish(evidence,std::move(inputs)); !why.empty()) evidence->line["error"]=why;
}

bool WantsWhole(u64 hash, u32 groups_x) {
    if (!WholeOn()) return false;
    Recorder::State& s = *Recorder::Instance().s_;
    const std::scoped_lock lock{s.m};
    if(GroupsOn() && s.in_frame && s.lit.back().number && !s.ending) {
        // Count all arrivals. Bound the heavy copies for recurring jobs.
        // An interval is not a producer ID for a different queue.
        const auto n=++s.lit.back().observed[hash];
        if(PostOn() && frame_passes::PostCount(hash))return n<=frame_passes::PostCount(hash);
        switch(hash) {
        case 0xee29a0b1: return FurOn() && n<=16;
        case 0xeb218825: case 0xa3c4525b: return n<=8;
        case Core::Vkb::Wet::Elapse: case Core::Vkb::Wet::Intersect:
        case Core::Vkb::Wet::Force: case Core::Vkb::Wet::ForcePaint:
            return n<=3;
        // Each of these four saves whole multi-megabyte simulation pools.
        // Preserve the usual coverage. The effects capture selects larger
        // batches separately, at most one extra dispatch per later frame.
        case 0x1171c360: case 0xa4f2ed2d: case 0x82c47ba4: case 0x7a83ef95:
            return (n==1 && *s.lit.back().number==0) ||
                   (EffectsOn() && frame_passes::ExtraParticleSample(*s.lit.back().number,hash,groups_x,s.lit.back().came.contains(hash)));
        case 0x252f2091: return n==1;
        // The occlusion's tile cull: it writes the 480-byte list the occlusion dispatch (0x1930bb5e, a lighting tap) reads.
        case 0xb3400085: return n==1;
        // The two programs that follow the fog volume (0x572b61b9, a lighting tap) in S22: the new volume over the depth, then its
        // aberration. One each a frame; the fog's offline case (tests/scene_replay/fog_live.cpp) runs the three as one stage.
        case 0x8bcef68b: case 0x8d146043: return n==1;
        }
    }
    return std::find(s.tapped_whole.begin(), s.tapped_whole.end(), hash) != s.tapped_whole.end();
}
std::string KeepModule(std::span<const u32> spv) {
    if (!WholeOn()) return {};
    Recorder::State& s = *Recorder::Instance().s_;
    const std::scoped_lock lock{s.m}; // (End sets `ending` under it, and the file closes after that)
    return s.ending || s.frames == nullptr ? std::string{} : s.pieces.Put(std::span<const u8>{reinterpret_cast<const u8*>(spv.data()), spv.size_bytes()}).Text();
}
TapCopy TapDispatch(u64 hash, u32 x, u32 y, u32 z, bool async, std::span<const TapBinding> bindings, std::span<const vk::DescriptorBufferInfo> infos, const TapRest* rest) {
    Recorder::State& s = *Recorder::Instance().s_;
    const std::scoped_lock lock{s.m};
    if (s.ending || (rest == nullptr && std::find(s.tapped.begin(), s.tapped.end(), hash) == s.tapped.end())) return {};
    if (rest != nullptr) { // (before anything can go wrong with it)
        ++s.came[hash];
        if (s.in_frame) ++s.lit.back().came[hash];
    }
    auto f = std::make_shared<Flight>();
    f->dispatch = std::make_unique<Tapped>();
    Tapped& t = *f->dispatch;
    t.hash = hash, t.x = x, t.y = y, t.z = z, t.async = async, t.bindings.assign(bindings.begin(), bindings.end()), t.whole = rest != nullptr;
    const auto lack = [&](const std::string& what) { t.missing += (t.missing.empty() ? "" : "; ") + what; };
    u64 used = 0;
    for (std::size_t i = 0; i < infos.size(); ++i) {
        const u64 skip = i < bindings.size() ? bindings[i].offset : 0;
        u64 n = infos[i].range != VK_WHOLE_SIZE && infos[i].range > skip ? infos[i].range - skip : 0;
        if (rest == nullptr && n > s.tap_most_read && !(i < bindings.size() && bindings[i].written)) n = 0;
        if (rest != nullptr && (infos[i].range == VK_WHOLE_SIZE || n > (64u << 20))) n = 0, lack(fmt::format("buffer {} is too large or without a size", i));
        f->dispatch->at.emplace_back(used, n & ~u64{3}), used += (n + 63) & ~u64{63};
        const bool before = rest != nullptr && i < bindings.size() && bindings[i].written;
        t.written_before.emplace_back(used, before ? n & ~u64{3} : 0);
        if (before) used += (n + 63) & ~u64{63};
    }
    if (rest != nullptr) {
        for (std::size_t i = 0; i < rest->images.size(); ++i) {
            Tapped::Image& x = t.images.emplace_back();
            x.ask = rest->images[i], x.before.view = x.after.view = x.ask.view;
            if (!Core::Vkb::ViewImageFor(x.ask.view, x.before.image)) { lack(fmt::format("image {} is not there", i)); continue; }
            x.after.image = x.before.image;
            std::string why = LayoutWhole(x.before, used);
            if (why.empty() && x.ask.written) why = LayoutWhole(x.after, used);
            if (!why.empty()) x.before.regions.clear(), x.after.regions.clear(), lack(fmt::format("image {}: {}", i, why));
        }
        json samplers = json::array();
        for (std::size_t i = 0; i < rest->samplers.size(); ++i) {
            samplers.push_back(json::parse(rest->samplers[i], nullptr, false));
            if (!samplers.back().is_array()) samplers.back() = nullptr, lack(fmt::format("sampler {}", i));
        }
        if (rest->module.empty()) lack("the program");
        t.args = rest->args, t.args_at = rest->args_at, t.args_to = used = (used + 63) & ~u64{63};
        used += 64;
        t.rest = {{"samplers", std::move(samplers)}, {"push", std::vector<u32>(rest->push.begin(), rest->push.end())}, {"push_offsets", {rest->push_offsets_at, rest->push_offsets}}, {"module", rest->module},
                  {"subgroup", rest->subgroup}, {"frame", s.in_frame ? json(s.lit.size() - 1) : json()}, {"indirect", static_cast<bool>(rest->args)}};
        if (!rest->reference_module.empty()) t.rest["reference_module"] = rest->reference_module;
        if (EffectsOn() && frame_passes::IsParticle(hash)) {
            if (rest->particle_constants.size()!=496) lack("particle publication");
            else t.rest["particle_publication"]=s.pieces.Put(rest->particle_constants).Text();
            t.rest["particle_owned"]=rest->particle_owned;
            // A check of the private descriptor alone would compare a
            // publication against a copy of itself. Save the original
            // descriptor range before the dispatch as an independent check.
            const auto& src=rest->particle_source;
            if(!src.buffer || (src.offset&3) || src.range!=496)lack("original particle binding");
            else {
                t.particle_source=src;
                t.particle_to=used;
                used+=512;
            }
        }
        if (uploads::Enabled()) {
            using namespace Core::Vkb;
            TrackContents();
            std::vector<DeviceBorrow> batch;
            json rows=json::array();
            const auto observe=[&](ContentAsk ask, vk::ImageView image, u64 slot, u64 handle, u64 offset) {
                ContentFacts got{};
                PeekContents({&ask,1},{&got,1});
                const bool matches=got.there && got.id && got.handle &&
                    (image ? (ask.view!=0 && got.handle==handle) :
                             (!ask.view && got.handle==handle && got.offset==offset));
                rows.push_back({ask.view?"image":"buffer",slot,got.id,got.stamp,matches});
                if (matches) batch.push_back({ask,got,image});
            };
            for (std::size_t i=0;i<infos.size() && i<bindings.size();++i) {
                auto b=bindings[i];
                if (!b.address || !t.at[i].second) continue;
                observe({.address=b.address,.size=t.at[i].second},{},i,
                        reinterpret_cast<u64>(static_cast<VkBuffer>(infos[i].buffer)),infos[i].offset+b.offset);
            }
            for (std::size_t i=0;i<t.images.size();++i) {
                const auto& x=t.images[i];
                observe({.view=x.ask.view},x.ask.bound,i,reinterpret_cast<u64>(static_cast<VkImage>(x.before.image.image)),0);
            }
            if (rest->args) observe({.address=rest->args_address,.size=12},{},infos.size(),
                reinterpret_cast<u64>(static_cast<VkBuffer>(rest->args)),rest->args_at);
            f->borrowed=PinDeviceObjects(batch);
            bool stale=false;
            if (f->borrowed) {
                batch.back().expected.stamp ^= 1;
                stale=!PinDeviceObjects(batch);
            }
            t.rest["device_borrow"]={{"rows",std::move(rows)},{"count",batch.size()},{"stale_refused",stale}};
        }
        ++s.whole, s.whole_missing += !t.missing.empty();
    }
    if (used == 0 || s.tap_bytes.load(std::memory_order_relaxed) + used > (u64{1536} << 20) || !f->host.Make(Core::Vkb::Device::Instance().GetAllocator(), used, render::gpu::HostBuffer::For::Reading)) {
        ++s.taps_left;
        return {};
    }
    s.tap_bytes.fetch_add(used, std::memory_order_relaxed), ++s.taps;
    s.Fly(f);
    std::function<void(vk::CommandBuffer, std::span<const vk::DescriptorBufferInfo>)> before;
    if (rest != nullptr) before = [f](vk::CommandBuffer cmd, std::span<const vk::DescriptorBufferInfo> now) {
        Tapped& t = *f->dispatch;
        if (uploads::Enabled()) {
            VStream::WhenValue([f](u64 value){f->released.store(value,std::memory_order_release);});
            auto& versions=t.rest["upload_versions"];
            versions=json::array();
            for (std::size_t i=0;i<now.size() && i<t.bindings.size() && i<t.at.size();++i) {
                const auto n=t.at[i].second;
                if (t.bindings[i].written || (n!=16384 && n!=94208)) continue;
                const auto buffer=reinterpret_cast<u64>(static_cast<VkBuffer>(now[i].buffer));
                const auto v=uploads::Lookup({buffer,now[i].offset+t.bindings[i].offset,n},t.bindings[i].address);
                if (v.serial) versions.push_back({i,v.serial,v.published.Text(),v.recorded.Text(),v.frozen});
            }
        }
        Before(cmd);
        for (std::size_t i = 0; i < now.size() && i < t.written_before.size(); ++i) {
            if (const auto [at, bytes] = t.written_before[i]; bytes != 0) cmd.copyBuffer(now[i].buffer, f->host.Handle(), vk::BufferCopy{.srcOffset = now[i].offset + t.bindings[i].offset, .dstOffset = at, .size = bytes});
        }
        for (const auto& x : t.images) if (!x.before.regions.empty()) cmd.copyImageToBuffer(x.before.image.image, vk::ImageLayout::eGeneral, f->host.Handle(), x.before.regions);
        if (t.args) cmd.copyBuffer(t.args, f->host.Handle(), vk::BufferCopy{.srcOffset = t.args_at, .dstOffset = t.args_to, .size = 12});
        if(t.particle_source.buffer)cmd.copyBuffer(t.particle_source.buffer,f->host.Handle(),
            vk::BufferCopy{.srcOffset=t.particle_source.offset,.dstOffset=t.particle_to,.size=t.particle_source.range});
        Behind(cmd);
    };
    return {std::move(before), [f](vk::CommandBuffer cmd, std::span<const vk::DescriptorBufferInfo> now) {
        Before(cmd);
        for (std::size_t i = 0; i < now.size() && i < f->dispatch->at.size(); ++i) {
            const auto [at, bytes] = f->dispatch->at[i];
            if (bytes != 0) cmd.copyBuffer(now[i].buffer, f->host.Handle(), vk::BufferCopy{.srcOffset = now[i].offset + (i < f->dispatch->bindings.size() ? f->dispatch->bindings[i].offset : 0), .dstOffset = at, .size = bytes});
        }
        for (const auto& x : f->dispatch->images) if (!x.after.regions.empty()) cmd.copyImageToBuffer(x.after.image.image, vk::ImageLayout::eGeneral, f->host.Handle(), x.after.regions);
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
    json line{{"order", f.order.load()}, {"program", fmt::format("{:016x}", d.hash)}, {"groups", {d.x, d.y, d.z}}, {"async", d.async}, {"bindings", std::move(bindings)}};
    if (d.whole) {
        const auto keep = [&](u64 at, u64 bytes) { return pieces.Put(std::span<const u8>{f.host.As<const u8>() + at, bytes}).Text(); };
        json images = json::array(), before = json::array();
        for (const auto& x : d.images) {
            json j = x.before.regions.empty() ? json::object() : WholeFacts(x.before);
            j["view"] = x.ask.view, j["as"] = x.ask.as, j["written"] = x.ask.written;
            j["before"] = x.before.regions.empty() ? "" : keep(x.before.at, x.before.bytes), j["after"] = x.after.regions.empty() ? "" : keep(x.after.at, x.after.bytes);
            images.push_back(std::move(j));
        }
        for (const auto& [at, bytes] : d.written_before) before.push_back(bytes != 0 ? keep(at, bytes) : "");
        if (d.args) {
            const u32* n = reinterpret_cast<const u32*>(f.host.As<const u8>() + d.args_to);
            line["groups"] = {n[0], n[1], n[2]};
        }
        line["whole"] = d.rest, line["whole"]["images"] = std::move(images), line["whole"]["written_before"] = std::move(before), line["whole"]["missing"] = d.missing;
        if(d.particle_source.buffer)line["whole"]["particle_source"]=keep(d.particle_to,d.particle_source.range);
        if (d.rest.contains("device_borrow")) {
            auto& b=line["whole"]["device_borrow"];
            b["held"]=static_cast<bool>(f.borrowed);
            b["release"]=f.released.load();
            b["submit"]=f.value.load();
            b["completed"]=VStream::CompletedValue();
        }
    }
    const std::string t = line.dump() + "\n";
    if (dispatches != nullptr) std::fwrite(t.data(), 1, t.size(), dispatches);
    tap_bytes.fetch_sub(f.host.Bytes(), std::memory_order_relaxed);
}
void Recorder::End(json about) {
    const std::scoped_lock lock{s_->m};
    if (s_->ending || s_->frames == nullptr) return;
    s_->about = std::move(about);
    if (!s_->tapped_whole.empty() && s_->in_frame) s_->no_more_whole = s_->end_wanted = true; // (FrameLit or, if no frame comes any more, Main)
    else g_tapping.store(false, std::memory_order_release), s_->ending = true;
    if (!s_->thread) s_->thread = true, std::thread([s = s_] { s->Main(); }).detach();
    s_->wake.notify_one();
}
void Recorder::State::Main() {
    Common::SetCurrentThreadName("SceneCaptureOut");
    for (;;) {
        std::shared_ptr<Flight> f;
        {
            std::unique_lock lock{m};
            const auto more = [&] { return !flying.empty() || ending; };
            while (!more()) {
                const bool waits = end_wanted;
                if (!waits) wake.wait(lock, [&] { return more() || end_wanted; });
                else if (!wake.wait_for(lock, std::chrono::seconds{5}, more)) ending = true, g_tapping.store(false, std::memory_order_release); // (the frame stays marked as not seen to its end)
            }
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
            j = f.wanted.forward_inputs ? WholeFacts(t) : FormatFacts(t);
            j["view"] = t.view, j["piece"] = t.regions.empty() ? "" : pieces.Put(std::span<const u8>{host + t.at, t.bytes}).Text();
            if (!f.wanted.forward_inputs && !t.regions.empty()) copied[t.view] = {LabelOf(c), j};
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
    if (f.wanted.forward_inputs) return;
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
    json came_by = json::object();
    for (const auto& [program, n] : came) came_by[fmt::format("{:016x}", program)] = n;
    j["whole_came_by"] = std::move(came_by);
    if(FurOn()) j["fur_capture"]=true;
    if(EffectsOn()) j["effects_capture"]=true;
    if(PostOn()) j["post_capture"]=true;
    json by_frame = json::array(); // ("whole": {"frame"} of a dispatch is the place in this list)
    for (const Lit& f : lit) {
        json in = json::object();
        for (const auto& [program, n] : f.came) in[fmt::format("{:016x}", program)] = n;
        by_frame.push_back({{"n", f.number ? json(*f.number) : json()}, {"seen_to_the_end", f.seen_to_the_end}, {"came_by", std::move(in)}});
        if(GroupsOn()) {
            auto& observed=by_frame.back()["observed"]=json::object();
            for(auto [program,n]:f.observed) observed[fmt::format("{:016x}",program)]=n;
            if(f.late) {
                auto& out=by_frame.back()["late"];
                out=f.late->line;
                out["snapshots"]=f.late->snapshots;
                for(auto& [name,captured]:f.references) out["inputs"][name]=captured->line;
            }
        }
        if (f.forward) {
            auto& out=by_frame.back()["s16"];
            out=f.forward->line;
            out["snapshots"]=f.forward->snapshots;
            if (f.leading) out["leading_inputs"]=f.leading->line;
            if (f.sorted) out["inputs"]=f.sorted->line;
            if (out["steps"].size()!=4 || out["snapshots"].size()!=4)
                out["error"]="incomplete S16 boundaries";
        }
        if (f.mask) {
            by_frame.back()["s11"] = f.mask->line;
            by_frame.back()["s11"]["snapshots"] = f.mask->snapshots;
        }
    }
    j["whole_frames"] = std::move(by_frame);
    j["dispatches"] = {{"kept", taps}, {"left_out", taps_left}, {"whole", whole}, {"whole_missing_something", whole_missing}};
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
