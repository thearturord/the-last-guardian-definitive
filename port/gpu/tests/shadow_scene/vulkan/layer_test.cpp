// SPDX-License-Identifier: GPL-2.0-or-later
// shadow_live/layer.cpp against a made-up object table: may the layer be copied? Every way its contents can change must make it be drawn again, and a write
// that nobody announced must be found by the watch. Links the real layer.cpp; the port's object and stream modules are the few functions below.
#include <cstdio>
#include <map>
#include "shadow_live/layer.h"
#include "shadow_scene/content.h"
#include "native/native_vkb_stream.h"

namespace {
int g_checks = 0, g_failed = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
std::map<u64, Core::Vkb::ContentFacts> g_buffers, g_textures; // by address, by view
std::vector<u64> g_watched;
void (*g_seen)(u64) = nullptr;
} // namespace
namespace Core::Vkb {
void PeekContents(std::span<const ContentAsk> asks, std::span<ContentFacts> out) {
    for (std::size_t i = 0; i < asks.size(); ++i) {
        const auto& in = asks[i].view != 0 ? g_textures : g_buffers;
        const auto it = in.find(asks[i].view != 0 ? asks[i].view : asks[i].address);
        out[i] = it != in.end() ? it->second : ContentFacts{};
    }
}
bool FindBuffer(u64 address, u64, BufferWindow& out) {
    const auto it = g_buffers.find(address);
    if (it == g_buffers.end()) return false;
    out = {}, out.buffer = reinterpret_cast<VkBuffer>(it->second.handle), out.offset = it->second.offset, out.device = it->second.watchable;
    return true;
}
bool ViewForCompute(u64 view, vk::ImageViewType, vk::CommandBuffer, vk::ImageView& out, vk::Image* image) {
    const auto it = g_textures.find(view);
    if (it == g_textures.end()) return false;
    out = reinterpret_cast<VkImageView>(view), *image = reinterpret_cast<VkImage>(it->second.handle);
    return true;
}
namespace Stream {
void WatchWrites(std::vector<u64> handles, void (*seen)(u64)) { g_watched = std::move(handles), g_seen = seen; }
} // namespace Stream
} // namespace Core::Vkb

using namespace Core::ShadowOwn;
using Use = shadow::LayerBook::Use;
int main() {
    const auto key = [](u32 i) { shadow::Key k; k.index = i, k.generation = 1; return k; };
    DrawSet set;
    for (u32 i = 0; i < 4; ++i) set.buffers.push_back({key(i), {0x1000 * (i + 1), 64, 4}, 4}), set.places.Put(key(i), i);
    set.textures.push_back({key(9), 77}), set.places.Put(key(9), 4);
    using Name = shadow::StillLayer::Name;
    const Name n1{key(100), 0}, n2{key(200), 1}, n3{key(300), 2};
    set.members = {{n1, {0, 1}}, {n2, {2, 3}}, {n3, {3, 4}}};
    shadow::ContentClock clock;
    for (u32 i = 0; i < 4; ++i) g_buffers[0x1000 * (i + 1)] = {.id = 10 + i, .handle = 0x50 + i, .there = true, .watchable = true};
    g_textures[77] = {.id = 20, .handle = 0x60, .there = true, .watchable = true};
    Layer layer;
    u64 serial = 0;
    const auto ask = [&](u64 number = 1) { // a job that is recorded at once
        Layer::Fill fill;
        const Use use = layer.Decide(++serial, number, clock.Label(), set, fill);
        if (use == Use::Make) Layer::Watch(std::move(fill));
        return use;
    };
    const auto write = [&](Core::Vkb::ContentFacts& f) { const u64 s = clock.Begin(); f.stamp = s, clock.End(s); if (g_seen != nullptr && std::find(g_watched.begin(), g_watched.end(), f.handle) != g_watched.end()) g_seen(f.handle); };
    CHECK(ask() == Use::Make && ask() == Use::Copy && ask() == Use::Copy && g_watched.size() == 5);
    write(g_buffers[0x2000]);
    CHECK(ask() == Use::Make && ask() == Use::Copy); // written in place
    write(g_textures[77]);
    CHECK(ask() == Use::Make && ask() == Use::Copy);
    g_buffers[0x1000].id = 99;                       // another object at the same address, never written since
    CHECK(ask() == Use::Make && ask() == Use::Copy);
    g_buffers[0x1000].handle = 0x99;                 // it moved to other device memory
    CHECK(ask() == Use::Make && ask() == Use::Copy && layer.n.unannounced == 0);
    CHECK(ask(2) == Use::Make && ask(2) == Use::Copy); // another layer
    // a write on its way when the label is taken: not covered
    const u64 open = clock.Begin();
    g_buffers[0x3000].stamp = open;
    CHECK(ask(2) == Use::Make && ask(2) == Use::Make); // (its label was before the write)
    clock.End(open);
    CHECK(ask(2) == Use::Make && ask(2) == Use::Copy);
    CHECK(layer.TakeRejected() == (std::vector<Name>{n2})); // (three times the same buffer: its section goes)
    // nobody announced it: the watch saw it recorded
    g_seen(0x51);
    CHECK(layer.n.unannounced == 0 && ask(2) == Use::Make && layer.n.unannounced == 1 && ask(2) == Use::Copy);
    { // a write recorded between two fills is the earlier one's: the later fill is behind it
        Layer::Fill first, second;
        write(g_buffers[0x2000]);
        CHECK(layer.Decide(++serial, 2, clock.Label(), set, first) == Use::Make);
        write(g_buffers[0x2000]);
        CHECK(layer.Decide(++serial, 2, clock.Label(), set, second) == Use::Make);
        Layer::Watch(std::move(first)), g_seen(0x51), Layer::Watch(std::move(second));
        CHECK(ask(2) == Use::Copy && layer.n.unannounced == 1);
    }
    (void)layer.TakeRejected();
    // what cannot be watched: drawn, nothing kept, and its section out at once
    g_buffers[0x4000].watchable = false;
    CHECK(ask(2) == Use::Draw && ask(2) == Use::Draw);
    const auto out = layer.TakeRejected();
    CHECK(std::find(out.begin(), out.end(), n2) != out.end() && std::find(out.begin(), out.end(), n3) != out.end() && std::find(out.begin(), out.end(), n1) == out.end());
    g_buffers[0x4000].watchable = true;
    CHECK(ask(2) == Use::Make && ask(2) == Use::Copy);
    { // changes are counted by object and only close together
        (void)layer.TakeRejected();
        for (u32 i = 0; i < 5; ++i) { // another buffer at the address each time (what loads does that): no one's fault
            g_buffers[0x1000].id = 500 + i;
            CHECK(ask(2) == Use::Make && ask(2) == Use::Copy);
        }
        CHECK(layer.TakeRejected().empty());
        for (u32 i = 0; i < 5; ++i) { // seldom
            write(g_buffers[0x3000]), serial += 700;
            CHECK(ask(2) == Use::Make && ask(2) == Use::Copy);
        }
        CHECK(layer.TakeRejected().empty());
        for (u32 i = 0; i < 2; ++i) write(g_buffers[0x3000]), (void)ask(2);
        CHECK(layer.TakeRejected() == (std::vector<Name>{n2}));
    }
    g_buffers.erase(0x4000);
    CHECK(ask(2) == Use::Draw);
    layer.Forget();
    CHECK(ask(2) == Use::Draw);
    // names to the device: what is gone is empty, not stale
    Bound b;
    const auto f = b.FindBuffers(set);
    CHECK(f.missing == 1 && b.buffers.size() == 4 && !b.buffers[3].buffer && b.FindTextures(set));
    const auto bind = BindingsOf(set, b, key(50), {}, {}, {}, 1, {});
    CHECK(bind.buffer(key(0)) && !bind.buffer(key(3)) && !bind.buffer(key(8)) && bind.image(key(9)) && bind.image(key(50)) && !bind.image(key(0)));
    g_textures.clear();
    CHECK(!b.FindTextures(set) && !BindingsOf(set, b, key(50), {}, {}, {}, 1, {}).image(key(9)));
    std::printf("%s live layer: %d checks, %d failed\n", g_failed == 0 ? "PASS" : "FAIL", g_checks, g_failed);
    return g_failed != 0;
}
