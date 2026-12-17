// SPDX-License-Identifier: GPL-2.0-or-later
// The running game's path without the game: the built library itself, with a device of its own (no window), over a cave dataset's memory. live LIB DATASET
// Both lights, frame after frame, with the calls the game's frame makes, in their order: Take, Publish, Plan, Settle, the pass (Draw), the submission. What has to hold is what a launch's guard
// asks for: ours recorded, run by the GPU (its timer says so) and the game's not needed; then the same with every failure that can be asked for, and recovery after it.
// Launches two1 and two2 were each lost to state that only one light had; the replay starts behind it and a stand-in game cannot show it.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <optional>
#include <string>
#include "shim/sdl_window.h"
#include "content.h"
#include "dataset.h"
#include "native/native_vkb_objects.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "render_core/image_diff.h"
#include "scene_replay/guest.h"
#include "shadow_live/own.h"
extern "C" { __thread void* runtime_fault_recover = nullptr; }
namespace {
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
} // namespace
// The library's three questions about the game's buffers and textures, answered from the dataset (it asks through its symbol table, and the program's come first). In the game the engine's
// objects are registered as they are made; everything else in this test is the library's own.
namespace Core::Vkb {
void PeekContents(std::span<const ContentAsk> asks, std::span<ContentFacts> out) {
    for (std::size_t i = 0; i < asks.size(); ++i) {
        const bool there = asks[i].view != 0 ? TextureHeld(asks[i].view) != nullptr : asks[i].size != 0 && BufferExists(asks[i].address, asks[i].size);
        out[i] = {.id = there ? (asks[i].view != 0 ? asks[i].view : asks[i].address) : 0, .stamp = 1, .handle = 1, .there = there, .watchable = there};
        g_not_there.fetch_add(!there);
    }
}
bool FindBuffer(u64 address, u64 size, BufferWindow& out) {
    const std::scoped_lock lock{g_lookup};
    const auto* b = BufferHeld(address, size);
    if (b == nullptr) return g_not_there.fetch_add(1), false;
    const auto x = g_content->Buffer(*g_set, b->piece);
    out = {x.buffer, x.offset + (address - b->address), true};
    return true;
}
bool ViewForCompute(u64 view_id, vk::ImageViewType, vk::CommandBuffer, vk::ImageView& out, vk::Image* image) {
    const std::scoped_lock lock{g_lookup};
    const auto* t = TextureHeld(view_id);
    const auto x = t != nullptr ? g_content->Texture(*g_set, *t) : std::nullopt;
    if (!x) return g_not_there.fetch_add(1), false;
    out = x->view;
    if (image != nullptr) *image = x->image;
    return true;
}
} // namespace Core::Vkb
int main(int, char** argv) {
    setenv("TLG_SHADOW_OWN", "1", 1), setenv("TLG_SHADOW_LIGHTS", "2", 1), setenv("TLG_VKB", "1", 1);
    dataset::Set set;
    if (const std::string why = set.Open(argv[2]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    replay::Mapped memory;
    const std::array<replay::Range, 2> places{{{0x8'0000'0000ull, 0x8'4000'0000ull}, {0x10'0000'0000ull, 0x20'0000'0000ull}}};
    if (const std::string why = memory.Reserve(places); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    void* lib = dlopen(argv[1], RTLD_LAZY | RTLD_GLOBAL);
    if (lib == nullptr) return std::printf("FAIL %s\n", dlerror()), 1;
    namespace O = Core::ShadowOwn;
    Find<void(u64)>(lib, "_ZN4Core10NativeDraw12SetImageBaseEm")(set.about["image_base"].get<u64>()), Core::NativeGuest::g_image_base = set.about["image_base"];
    auto* take = Find<bool(u64, u64, u64, std::vector<u64>&)>(lib, "_ZN4Core9ShadowOwn4TakeEmmmRSt6vectorImSaImEE");
    auto* publish = Find<bool(u64, u64, u64, bool)>(lib, "_ZN4Core9ShadowOwn7PublishEmmmb"); auto* plan = Find<void(u32)>(lib, "_ZN4Core9ShadowOwn4PlanEj"); auto* settle = Find<bool(u32)>(lib, "_ZN4Core9ShadowOwn6SettleEj");
    auto* owns = Find<bool(u64)>(lib, "_ZN4Core9ShadowOwn4OwnsEm"); auto* draw = Find<bool(const O::PassIn&, O::Drawn&)>(lib, "_ZN4Core9ShadowOwn4DrawERKNS0_6PassInERNS0_5DrawnE");
    auto* report = Find<nlohmann::json()>(lib, "_ZN4Core9ShadowOwn6ReportB5cxx11Ev"); auto* faults = Find<void(u32)>(lib, "_ZN4Core9ShadowOwn9SetFaultsEj");
    auto* note_view = Find<void(int, u64, u64)>(lib, "_ZN4Core12NativeDevice8NoteViewENS0_4KindEmm"); auto* submit = Find<void()>(lib, "_ZN4Core3Vkb14SubmitGraphicsEv"); auto* drain = Find<void()>(lib, "_ZN4Core3Vkb6Stream5DrainEv"); auto* value = Find<u64()>(lib, "_ZN4Core3Vkb6Stream9LastValueEv"); auto* wait = Find<void(u64)>(lib, "_ZN4Core3Vkb6Stream4WaitEm");
    auto* begin_timer = Find<void(void*, u32)>(lib, "_ZN4Core9ShadowOwn9GameTimerC1Ej"); auto* end_timer = Find<void(void*)>(lib, "_ZN4Core9ShadowOwn9GameTimerD1Ev");
    const auto put = [&](const std::string& runs) { if (const std::string why = memory.Put(set.Runs(runs), set.pieces); !why.empty()) std::printf("FAIL %s\n", why.c_str()), std::exit(1); };
    put(set.about["base"]["runs"]);
    // the device, as the presenter makes it, without a window
    alignas(64) static u8 no_window[sizeof(Frontend::WindowSDL)]{}; // (only its window_info is read: all zero is Headless)
    auto& window = reinterpret_cast<Frontend::WindowSDL&>(no_window);
    static void* instance = ::operator new(1 << 16, std::align_val_t{64}); static void* scheduler = ::operator new(1 << 16, std::align_val_t{64});
    std::memset(instance, 0, 1 << 16), std::memset(scheduler, 0, 1 << 16);
    Find<void(void*, Frontend::WindowSDL&, int, bool, bool)>(lib, "_ZN9VkbVulkan8InstanceC1ERN8Frontend9WindowSDLEibb")(instance, window, -1, false, false);
    Find<void(void*, const void*)>(lib, "_ZN9VkbVulkan9SchedulerC1ERKNS_8InstanceE")(scheduler, instance);
    Find<void(const void*, void*)>(lib, "_ZN4Core3Vkb6Device4InitERKN9VkbVulkan8InstanceERNS2_9SchedulerE")(instance, scheduler);
    dataset::Content content;
    const auto& made = *static_cast<const VkbVulkan::Instance*>(instance);
    content.d.gpu = made.GetPhysicalDevice(), content.d.device = made.GetDevice(), content.d.queue = made.GetGraphicsQueue(), content.d.vma = made.GetAllocator();
    content.d.pool = headless::Vk(content.d.device.createCommandPool({.queueFamilyIndex = made.GetGraphicsQueueFamilyIndex()}));
    g_content = &content, g_set = &set;
    std::puts("device made"), std::fflush(stdout);
    auto* view_image = Find<bool(u64, Core::Vkb::ViewImage&)>(lib, "_ZN4Core3Vkb12ViewImageForEmRNS0_9ViewImageE");
    constexpr u32 N = 2048, RunUp = 34; // (views in a row before the game stops preparing one: render::StreakToTake, 30)
    const auto picture = [&](u64 dsv) { // (the atlas slot as the library left it)
        std::vector<float> out(std::size_t{N} * N);
        Core::Vkb::ViewImage v;
        if (!view_image(dsv, v) || v.width != N || v.height != N) return std::vector<float>{};
        render::gpu::HostBuffer host;
        if (!host.Make(content.d.vma, out.size() * 4, render::gpu::HostBuffer::For::Reading)) return std::vector<float>{};
        content.d.Run([&](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            const vk::BufferImageCopy part{.imageSubresource = {vk::ImageAspectFlagBits::eDepth, v.range.baseMipLevel, v.range.baseArrayLayer, 1}, .imageExtent = {N, N, 1}};
            cb.copyImageToBuffer(v.image, vk::ImageLayout::eGeneral, host.Handle(), part);
            headless::Device::Everything(cb);
        });
        std::memcpy(out.data(), host.As<u8>(), out.size() * 4);
        return out;
    };
    u64 same = 0, differ = 0;
    struct Light { u64 view{}, record{}, dsv{}, sampler{}; u32 type{}; float reference{}; };
    u32 frames = 0, rounds = 0;
    nlohmann::json last;
    const auto of = [](const nlohmann::json& r, u32 n) -> const nlohmann::json& { return n == 0 ? r : r["second_light"]; };
    const auto gpu = [](const nlohmann::json& x) { return x["totals"]["gpu_ours_whole"]["n"].get<u64>(); };
    for (const auto& [order, runs] : set.memory) {
        put(runs);
        for (const auto& f : set.frames) {
            if (dataset::Set::Order(f.line) != order) continue;
            const std::string at = "frame " + std::to_string(f.Number());
            const u64 scene = f.line["scene"];
            const auto other = std::find_if(set.passes.begin(), set.passes.end(), [&](const auto& p) { return p.Number() == f.Number() && p.line["pass"] == "second_light"; });
            if (other == set.passes.end()) { Check(false, at + ": no second light"); continue; }
            std::array<Light, 2> lights;
            g_now = {&f, &*other};
            std::array<bool, 2> held{}, done{};
            const auto lay = [&](const char* moment) {
                for (const dataset::Frame* p : g_now) {
                    auto runs = set.Moment(*p, moment);
                    std::erase_if(runs, [&](const replay::Run& r) { return r.address < places[0].from; }); // (the pass's block, in the port's own heap: what is read there is handed to Draw)
                    if (const std::string why = memory.Overlay(runs, set.pieces); !why.empty()) std::printf("FAIL %s\n", why.c_str()), std::fflush(stdout), std::_Exit(1);
                }
            };
            const auto step = [&] { // one frame of the game: Take at the cull, Publish once the groups' lists and records are written (the dataset's later moment), the pass, the submit
                std::array<std::vector<u64>, 2> rest;
                std::array<bool, 2> taken{};
                lay("cull"); // (the copy of the whole memory is made a moment later: what the passes read then was kept with them)
                for (u32 n = 0; n < 2; ++n) taken[n] = take(scene, lights[n].view, lights[n].record, rest[n]);
                lay("batches");
                for (u32 n = 0; n < 2; ++n) publish(scene, lights[n].view, lights[n].record, taken[n]), plan(n);
                for (u32 n = 0; n < 2; ++n) settle(n);
                memory.Lift(), lay("pass");
                for (u32 n = 0; n < 2; ++n) {
                    held[n] = owns(lights[n].record);
                    O::Drawn out;
                    done[n] = draw({.frame_view = lights[n].record, .sampler_object = lights[n].sampler, .second_reference = lights[n].reference, .dsv_view = lights[n].dsv, .view_type = lights[n].type, .only_ours = held[n]}, out);
                }
                { alignas(16) u8 timer[64]{}; begin_timer(timer, 1), end_timer(timer); } // (the game's second pass is timed by the first light's: both must go on working)
                submit(), drain(), wait(value()); // (the game's graphics submit, all of it on the queue, and done)
                memory.Lift();
            };
            const auto round = [&](const char* what, bool must_draw) {
                step();
                for (u32 n = 0; n < 2 && must_draw; ++n) Check(done[n] && held[n], at + " " + what + ": light " + std::to_string(n) + (held[n] ? " is not drawn" : " is still prepared by the game"));
                last = report(), ++rounds;
            };
            const auto missing = memory.Guarded([&] {
                for (u32 n = 0; n < 2; ++n) {
                    const dataset::Frame& p = n == 0 ? f : *other;
                    Light& l = lights[n];
                    l = {.view = p.line["view"], .record = p.line["frame_view"], .type = p.line["view_type"]};
                    const u64 at_value = p.line["pass_block"].get<u64>() + 0x1a0;
                    for (const replay::Run& r : set.Moment(p, "pass")) if (const auto bytes = r.address <= at_value ? set.Bytes(r.name) : std::vector<u8>{}; at_value - r.address + 4 <= bytes.size()) std::memcpy(&l.reference, &bytes[at_value - r.address], 4);
                    const u64 rd = R<u64>(Core::NativeGuest::Global(0x0689eed8)), dsv = R<u64>(rd + 0x4168 + 8ull * (l.type - 1)); // (the slot's depth view: native_render_frame.cpp)
                    l.sampler = R<u64>(R<u64>(rd + 0x2d8) + 0x1e28); // (where OwnShadowInputs takes it; as the context stood at the cull)
                    l.dsv = R<u64>(dsv + 0x10);
                    if (frames == 0) note_view(VIEW_KIND, dsv, dsv + 0x40);
                }
                if (frames == 0) std::printf("samplers %llx %llx, views %llu %llu\n", static_cast<unsigned long long>(lights[0].sampler), static_cast<unsigned long long>(lights[1].sampler), static_cast<unsigned long long>(lights[0].dsv), static_cast<unsigned long long>(lights[1].dsv));
                if (frames == 0) for (u32 i = 0; i < RunUp; ++i) round("at the start", false); // (a streak before the game stops preparing a view)
                for (u32 i = 0; i < 3; ++i) round("taken over", i != 0); // (the jump to another frame may bring an object the last plan did not have: that view is the game's)
            });
            if (missing) { char hex[32]; std::snprintf(hex, sizeof hex, "%llx", static_cast<unsigned long long>(*missing)); Check(false, at + ": memory that is not in the dataset was read: " + hex); break; }
            const auto reference = [&](u32 n) {
                const auto ref = set.Bytes(dataset::Set::Of(g_now[n]->line["reference"]["piece"]));
                std::vector<float> x(ref.size() / 4);
                std::memcpy(x.data(), ref.data(), x.size() * 4);
                return x;
            };
            if (frames == 0) {
                for (const u32 bits : {0u, 1u, 2u, 4u, 8u, 15u}) {
                    (void)memory.Guarded([&] { for (u32 i = 0; i < RunUp; ++i) step(); last = report(); });
                    for (u32 n = 0; n < 2; ++n) Check(held[n] && done[n], at + ": ours ahead of failures " + std::to_string(bits) + ", light " + std::to_string(n));
                    const auto before = last;
                    std::array<u32, 2> empty{}, holes{};
                    const auto again = memory.Guarded([&] {
                        faults(bits != 0 ? bits | 16 : 0);
                        for (u32 i = 0; i < 12; ++i) {
                            step();
                            for (u32 n = 0; n < 2 && (bits == 8 || bits == 4); ++n) {
                                const auto mine = picture(lights[n].dsv);
                                empty[n] += !mine.empty() && std::all_of(mine.begin(), mine.end(), [](float x) { return x == 1.f; });
                                holes[n] += !mine.empty() && render::CompareDepth(mine, reference(n), N, 1.f).differing != 0;
                            }
                        }
                        faults(0);
                        last = report();
                    });
                    Check(!again, at + ": failures " + std::to_string(bits) + " do not fault");
                    for (u32 n = 0; n < 2; ++n) {
                        const auto &x = of(before, n), &y = of(last, n);
                        std::string moved;
                        for (const auto& [k, v] : y["recovery"].items()) if (v.is_number() && v != x["recovery"][k]) moved += " " + k + " +" + std::to_string(v.get<u64>() - x["recovery"][k].get<u64>());
                        for (const auto& [k, v] : y["views_left_to_the_game"].items()) if (const u64 was = x["views_left_to_the_game"].value(k, 0ull); v.get<u64>() != was) moved += " | left (" + k + ") +" + std::to_string(v.get<u64>() - was);
                        std::printf("  %s, failures %2u, light %u: drawn %llu, on the GPU %llu,%s\n", at.c_str(), bits, n, static_cast<unsigned long long>(y["views_drawn"].get<u64>() - x["views_drawn"].get<u64>()), static_cast<unsigned long long>(gpu(y) - gpu(x)), moved.c_str());
                        const auto grew = [&](const char* k) { return y["recovery"][k].get<u64>() > x["recovery"][k].get<u64>(); };
                        if (bits == 0) Check(y["views_drawn"].get<u64>() - x["views_drawn"].get<u64>() == 12, at + ": without failures every view is drawn, light " + std::to_string(n));
                        if (bits == 1) Check(grew("preparation_completed_in_the_frame"), at + ": a refused plan gives the view back in the same frame, light " + std::to_string(n));
                        if (bits == 2) Check(grew("planned_again_for_other_values"), at + ": other values plan again, light " + std::to_string(n));
                        if (bits == 4) Check(grew("draws_left_out"), at + ": a buffer that is gone leaves its draws out, light " + std::to_string(n));
                        if (bits == 4) Check(holes[n] != 0, at + ": the left-out draws show in the picture, light " + std::to_string(n));
                        if (bits == 8) Check(empty[n] != 0, at + ": the cleared slot is empty, light " + std::to_string(n));
                        if (bits == 4 || bits == 8) std::printf("    pictures that differ %u, empty %u, of 12\n", holes[n], empty[n]);
                        if (bits == 8) Check(grew("slots_cleared"), at + ": a view nobody can draw is cleared, light " + std::to_string(n));
                    }
                }
                // and back: whole, in our hands
(void)memory.Guarded([&] { for (u32 i = 0; i < RunUp; ++i) step(); last = report(); });
                for (u32 n = 0; n < 2; ++n) Check(held[n] && done[n], at + ": ours again after the failures, light " + std::to_string(n));
            }
            for (u32 n = 0; n < 2; ++n) { // the slot against the game's own picture of this frame
                const auto theirs = reference(n);
                const auto mine = picture(lights[n].dsv);
                if (mine.size() != theirs.size() || mine.empty()) { Check(false, at + ": no picture of light " + std::to_string(n)); continue; }
                const auto d = render::CompareDepth(mine, theirs, N, 1.f);
                ++(d.differing == 0 ? same : differ);
                std::printf("%s light %u: %llu texels drawn, %llu differ from the game's (largest %.4f)\n", at.c_str(), n, static_cast<unsigned long long>(d.drawn_ours), static_cast<unsigned long long>(d.differing), double(d.max_abs));
            }
            ++frames;
        }
    }
    for (u32 n = 0; n < 2; ++n) {
        const auto& x = of(last, n);
        const u64 drawn = x["views_drawn"], timed = gpu(x), ns = x["totals"]["gpu_ours_whole"]["ns"];
        std::printf("light %u: %llu views drawn, %llu timed by the GPU (mean %.2f ms), %.0f draws a view, taken %llu, buffers not found %llu, refused %s\n", n, static_cast<unsigned long long>(drawn), static_cast<unsigned long long>(timed), timed != 0 ? double(ns) / 1e6 / double(timed) : 0.,
                    x["draws_per_view"].get<double>(), static_cast<unsigned long long>(x["taken"].get<u64>()), static_cast<unsigned long long>(x["lost_buffers"].get<u64>()), x["views_left_to_the_game"].dump().c_str());
        Check(drawn != 0 && timed + 8 >= drawn, "light " + std::to_string(n) + ": the GPU reports what was recorded, " + std::to_string(timed) + " of " + std::to_string(drawn));
    }
    std::printf("pictures: %llu the game's bit for bit, %llu not; lookups not in the dataset: %llu\n", static_cast<unsigned long long>(same), static_cast<unsigned long long>(differ), static_cast<unsigned long long>(g_not_there.load()));
    Check(last["totals"]["gpu_game_second"]["n"].get<u64>() != 0, "the game's second pass is timed too");
    std::printf("%s the running game's path over a dataset: %u frames, %u checks, %u failed\n", failed == 0 && frames != 0 ? "PASS" : "FAIL", frames, checks, failed);
    std::fflush(stdout), std::_Exit(failed != 0 || frames == 0);
}
