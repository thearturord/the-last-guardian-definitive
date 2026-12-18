// SPDX-License-Identifier: GPL-2.0-or-later
// library: the built libtlggpu.so as a native pass runs in it, without the game. A real device without a window, the recorded memory of a dataset at its own addresses, the engine's own submit;
// the library's questions about the game's buffers and textures are answered from the dataset. A case (live.cpp: the light views) makes the pass's own calls at the recorded moments and
// compares what the library left in its targets with the game's picture. tests/native_replay.sh runs every case; a launch needs its answer for the very library it loads.
// Every new native pass gets a case: it is the only test that runs the pass's state, its recording, its timers and its recovery together before a launch does.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include "shim/sdl_window.h"
#include "content.h"
#include "dataset.h"
#include "native/native_vkb_objects.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "render_core/image_diff.h"
#include "scene_replay/guest.h"
extern "C" { __thread void* runtime_fault_recover = nullptr; }
inline namespace library_test {
using dataset::u32, dataset::u64, dataset::u8;
using Core::NativeGuest::R;
template <class T> T* Find(void* lib, const char* name) { auto* p = reinterpret_cast<T*>(dlsym(lib, name)); if (p == nullptr) std::printf("FAIL the library has no %s\n", name), std::exit(1); return p; }
u32 checks = 0, failed = 0;
void Check(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL %s\n", what.c_str()); }
dataset::Content* g_content = nullptr;
const dataset::Set* g_set = nullptr;
std::array<const dataset::Frame*, 2> g_now{};
std::atomic<u64> g_not_there{0};
const dataset::BufferCopy* BufferIn(std::span<const dataset::Frame* const> frames, u64 address, u64 size) {
    for (const dataset::Frame* f : frames) {
        if (f == nullptr) continue;
        for (auto it = f->buffers.upper_bound({address, ~0ull}); it != f->buffers.begin();) { // (the copy that holds the range; they start at or before it)
            --it;
            if (it->second.piece.valid() && address + size <= it->first.first + it->first.second) return &it->second;
            if (address - it->first.first > (64u << 20)) break;
        }
    }
    return nullptr;
}
const dataset::BufferCopy* BufferHeld(u64 address, u64 size) { return BufferIn(g_now, address, size); }
/// Is there such a buffer at all? An engine object stays from frame to frame: a plan is made while the groups' rings still stand on the slot of the frame before, and the pass
/// reads them again as it draws (own.cpp, Submit). The bytes are always the frame's own (FindBuffer)
bool BufferExists(u64 address, u64 size) {
    static std::map<std::pair<u64, u64>, bool> known;
    static std::mutex m;
    const std::scoped_lock lock{m};
    const auto [it, fresh] = known.try_emplace({address, size});
    if (fresh) for (const auto* list : {&g_set->frames, &g_set->passes}) for (const dataset::Frame& f : *list) { const dataset::Frame* one = &f; it->second = it->second || BufferIn({&one, 1}, address, size) != nullptr; }
    return it->second;
}
const dataset::TextureCopy* TextureHeld(u64 view) {
    for (const dataset::Frame* f : g_now) if (f != nullptr) if (const auto t = f->textures.find(view); t != f->textures.end() && t->second.piece.valid()) return &t->second;
    return nullptr;
}
std::mutex g_lookup;
std::set<std::tuple<bool, u64, u64>>* g_asked = nullptr; ///< (g_lookup) ASKED=FILE: what a pass looks up while it is recorded (chain.cpp): image, address or view, bytes
/// Contents that arrive after a load: while `g_loading`, these buffers are there, under their final address, and hold nothing yet; then they are written, which the device says (stamp).
/// LATE=ADDRESS: just the buffer that holds it; otherwise one in four
std::atomic<bool> g_loading{false};
bool Late(u64 address, u64 size) {
    static const u64 only = [] { const char* e = std::getenv("LATE"); return e != nullptr ? std::strtoull(e, nullptr, 0) : 0ull; }();
    return only != 0 ? address <= only && only < address + size : (address >> 6) * 0x9e3779b97f4a7c15ull >> 62 == 0;
}
/// One pass's line for chain.cpp. Between two of them the stream has to be empty (Submit): a job looks its buffers up when it is recorded
void Told(std::ofstream& to, u64 frame, const char* pass, const std::set<std::tuple<bool, u64, u64>>& asked) {
    auto list = nlohmann::json::array();
    for (const auto& [image, at, bytes] : asked) list.push_back({image, at, bytes, 1, false}); // (the stage is not known here)
    to << nlohmann::json{{"frame", frame}, {"pass", pass}, {"all", std::move(list)}}.dump() << std::endl;
}
} // namespace library_test
// The library's three questions about the game's buffers and textures, answered from the dataset (it asks through its symbol table, and the program's come first). In the game the engine's
// objects are registered as they are made; everything else in this test is the library's own.
namespace Core::Vkb {
u64 ContentLabel() { return g_loading.load() ? 1 : 2; } // (the device's clock: 1 while loading, 2 once the late contents are written)
void PeekContents(std::span<const ContentAsk> asks, std::span<ContentFacts> out) {
    for (std::size_t i = 0; i < asks.size(); ++i) {
        // FindBuffer and the texture lookup use a distinct allocation per
        // recorded piece. A guest address alone cannot identify that storage.
        const auto& q = asks[i];
        const auto* t = q.view ? TextureHeld(q.view) : nullptr;
        const auto* b = !q.view && q.size ? BufferHeld(q.address, q.size) : nullptr;
        const bool there = t || b || (!q.view && q.size && BufferExists(q.address, q.size));
        const auto piece = t ? t->piece : b ? b->piece : dataset::Name{};
        static std::mutex guard;
        static std::map<dataset::Name, u64> handles;
        const std::scoped_lock lock{guard};
        const auto handle = piece.valid() ? handles.try_emplace(piece, handles.size()+1).first->second : 0;
        out[i] = {.id = there ? (q.view ? q.view : q.address) : 0,
                  .stamp = !q.view && !g_loading.load() && Late(q.address, q.size) ? 2u : 1u,
                  .handle = handle, .offset = b ? q.address - b->address : 0,
                  .there = there, .watchable = piece.valid()};
        g_not_there.fetch_add(!there);
    }
}
bool FindBuffer(u64 address, u64 size, BufferWindow& out) {
    const std::scoped_lock lock{g_lookup};
    if (g_asked != nullptr) g_asked->insert({false, address, size});
    const auto* b = BufferHeld(address, size);
    if (b == nullptr) return g_not_there.fetch_add(1), false;
    if (g_loading.load() && Late(address, size)) {
        static std::map<u64, dataset::Content::BufferBinding> blank;
        const u64 whole = std::bit_ceil(std::max<u64>(b->bytes, 4096));
        auto& nothing = blank[whole];
        if (!nothing.buffer) nothing = g_content->Blank(whole);
        out = {nothing.buffer, nothing.offset + (address - b->address), true};
        return true;
    }
    const auto x = g_content->Buffer(*g_set, b->piece);
    out = {x.buffer, x.offset + (address - b->address), true};
    return true;
}
bool ViewForCompute(u64 view_id, vk::ImageViewType, vk::CommandBuffer, vk::ImageView& out, vk::Image* image) {
    const std::scoped_lock lock{g_lookup};
    if (g_asked != nullptr) g_asked->insert({true, view_id, 1});
    const auto* t = TextureHeld(view_id);
    const auto x = t != nullptr ? g_content->Texture(*g_set, *t) : std::nullopt;
    if (!x) return g_not_there.fetch_add(1), false;
    out = x->view;
    if (image != nullptr) *image = x->image;
    return true;
}
} // namespace Core::Vkb
/// One per program
class Library {
public:
    dataset::Set set;
    replay::Mapped memory;
    dataset::Content content;
    void* lib{};
    /// Ends the program when it cannot. The switches of the passes have to be in the environment already
    void Open(const char* library, const char* dataset) {
        if (const std::string why = set.Open(dataset); !why.empty()) End(why);
        if (const std::string why = memory.Reserve(places_); !why.empty()) End(why);
        lib = dlopen(library, RTLD_LAZY | RTLD_GLOBAL);
        if (lib == nullptr) End(dlerror());
        Find<void(u64)>(lib, "_ZN4Core10NativeDraw12SetImageBaseEm")(set.about["image_base"].get<u64>()), Core::NativeGuest::g_image_base = set.about["image_base"];
        Put(set.about["base"]["runs"]);
        // the device, as the presenter makes it, without a window
        alignas(64) static u8 no_window[sizeof(Frontend::WindowSDL)]{}; // (only its window_info is read: all zero is Headless)
        auto& window = reinterpret_cast<Frontend::WindowSDL&>(no_window);
        static void* instance = ::operator new(1 << 16, std::align_val_t{64}); static void* scheduler = ::operator new(1 << 16, std::align_val_t{64});
        std::memset(instance, 0, 1 << 16), std::memset(scheduler, 0, 1 << 16);
        Find<void(void*, Frontend::WindowSDL&, int, bool, bool)>(lib, "_ZN9VkbVulkan8InstanceC1ERN8Frontend9WindowSDLEibb")(instance, window, -1, false, false);
        Find<void(void*, const void*)>(lib, "_ZN9VkbVulkan9SchedulerC1ERKNS_8InstanceE")(scheduler, instance);
        Find<void(const void*, void*)>(lib, "_ZN4Core3Vkb6Device4InitERKN9VkbVulkan8InstanceERNS2_9SchedulerE")(instance, scheduler);
        const auto& made = *static_cast<const VkbVulkan::Instance*>(instance);
        content.d.gpu = made.GetPhysicalDevice(), content.d.device = made.GetDevice(), content.d.queue = made.GetGraphicsQueue(), content.d.vma = made.GetAllocator();
        content.d.pool = headless::Vk(content.d.device.createCommandPool({.queueFamilyIndex = made.GetGraphicsQueueFamilyIndex()}));
        g_content = &content, g_set = &set;
        made_ = &made;
        std::puts("device made"), std::fflush(stdout);
        view_image_ = Find<bool(u64, Core::Vkb::ViewImage&)>(lib, "_ZN4Core3Vkb12ViewImageForEmRNS0_9ViewImageE");
        submit_ = Find<void()>(lib, "_ZN4Core3Vkb14SubmitGraphicsEv"), drain_ = Find<void()>(lib, "_ZN4Core3Vkb6Stream5DrainEv");
        wait_ = Find<void(u64)>(lib, "_ZN4Core3Vkb6Stream4WaitEm"), value_ = Find<u64()>(lib, "_ZN4Core3Vkb6Stream9LastValueEv");
    }
    /// The next state of the whole memory (Set::memory)
    void Put(const std::string& runs) {
        if (const std::string why = memory.Put(set.Runs(runs), set.pieces); !why.empty()) End(why);
    }
    /// The pages the frame's passes read at that moment, over the memory until it is lifted
    void Lay(const char* moment) {
        for (const dataset::Frame* p : g_now) {
            if (p == nullptr) continue;
            auto runs = set.Moment(*p, moment);
            std::erase_if(runs, [&](const replay::Run& r) { return r.address < places_[0].from; }); // (the pass's block, in the port's own heap: what is read there is handed to the pass)
            if (const std::string why = memory.Overlay(runs, set.pieces); !why.empty()) End(why);
        }
    }
    /// The frame stream, for a case that makes jobs before the library makes its first object (which starts it)
    void StartStream() const { Find<void(const VkbVulkan::Instance&)>(lib, "_ZN4Core3Vkb6Stream4InitERKN9VkbVulkan8InstanceE")(*made_); }
    /// The game's graphics submit: all of it on the queue, and done
    void Submit() const { submit_(), drain_(), wait_(value_()); }
    /// A depth target of N x N as the library left it, by its engine view. Empty: not known
    std::vector<float> Depth(u64 dsv, u32 N) {
        std::vector<float> out(std::size_t{N} * N);
        Core::Vkb::ViewImage v;
        render::gpu::HostBuffer host;
        if (!view_image_(dsv, v) || v.width != N || v.height != N || !host.Make(content.d.vma, out.size() * 4, render::gpu::HostBuffer::For::Reading)) return {};
        content.d.Run([&](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            const vk::BufferImageCopy part{.imageSubresource = {vk::ImageAspectFlagBits::eDepth, v.range.baseMipLevel, v.range.baseArrayLayer, 1}, .imageExtent = {N, N, 1}};
            cb.copyImageToBuffer(v.image, vk::ImageLayout::eGeneral, host.Handle(), part);
            headless::Device::Everything(cb);
        });
        std::memcpy(out.data(), host.As<u8>(), out.size() * 4);
        return out;
    }
    [[noreturn]] static void End(const std::string& why) { std::printf("FAIL %s\n", why.c_str()), std::fflush(stdout), std::_Exit(1); }

private:
    const VkbVulkan::Instance* made_{};
    std::array<replay::Range, 2> places_{{{0x8'0000'0000ull, 0x8'4000'0000ull}, {0x10'0000'0000ull, 0x20'0000'0000ull}}};
    bool (*view_image_)(u64, Core::Vkb::ViewImage&){};
    void (*submit_)(){};
    void (*drain_)(){};
    void (*wait_)(u64){};
    u64 (*value_)(){};
};
