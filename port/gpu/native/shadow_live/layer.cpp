// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_live/layer.h"
#include <algorithm>
#include <utility>
#include "native/native_vkb_stream.h"

namespace Core::ShadowOwn {
using shadow::Key;
using namespace shadow::live;
namespace VStream = Core::Vkb::Stream;

Bound::Found Bound::FindBuffers(const DrawSet& set) {
    Found f;
    buffers.clear(), buffers.reserve(set.buffers.size());
    for (const DrawSet::Buffer& b : set.buffers) {
        Core::Vkb::BufferWindow w;
        const bool there = Core::Vkb::FindBuffer(b.at.address, b.at.bytes, w) && w.buffer && w.offset % b.align == 0;
        buffers.push_back(there ? BufferBinding{w.buffer, w.offset, b.at.bytes} : BufferBinding{});
        f.missing += !there, f.in_place += there && !w.device;
    }
    return f;
}
bool Bound::FindTextures(const DrawSet& set) {
    bool all = true;
    textures.clear();
    for (const DrawSet::Texture& t : set.textures) {
        ImageBinding i{.layout = vk::ImageLayout::eGeneral};
        if (!Core::Vkb::ViewForCompute(t.view, vk::ImageViewType::e2D, vk::CommandBuffer{}, i.view, &i.image)) i = {}, all = false;
        textures.push_back(i);
    }
    return all;
}
Bindings BindingsOf(const DrawSet& set, const Bound& bound, const Key& atlas, const ImageBinding& slot, vk::Sampler sampler, vk::PipelineLayout layout, u64 alignment, vk::QueryPool probes) {
    return {.buffer = [&](const Key& k) -> std::optional<BufferBinding> {
                const std::size_t at = set.places.Find(k);
                return at < bound.buffers.size() && set.buffers[at].key == k && bound.buffers[at].buffer ? std::optional{bound.buffers[at]} : std::nullopt;
            },
            .image = [&, atlas, slot](const Key& k) -> std::optional<ImageBinding> {
                if (k == atlas) return slot;
                const std::size_t at = set.places.Find(k) - set.buffers.size();
                return at < bound.textures.size() && set.textures[at].key == k && bound.textures[at].view ? std::optional{bound.textures[at]} : std::nullopt;
            },
            .sampler = [sampler](u32) { return sampler; },
            .pipeline = [&](const PipelineKey& k) {
                const auto it = std::find_if(set.pipelines.begin(), set.pipelines.end(), [&](const auto& p) { return p.first == k; });
                return it != set.pipelines.end() ? it->second : vk::Pipeline{};
            },
            .layout = layout, .storage_alignment = alignment, .probes = probes};
}

namespace { // the write watch: one layer
struct Seen {
    std::mutex m;
    std::vector<std::pair<u64, u64>> writes; ///< the fill it came after, the handle
    std::atomic<u64> fill{0};
} g_seen;
void SeenWrite(u64 handle) {
    const std::scoped_lock lock{g_seen.m};
    if (g_seen.writes.size() < 256) g_seen.writes.emplace_back(g_seen.fill.load(std::memory_order_relaxed), handle);
}
} // namespace

void Layer::Changed(const DrawSet& set, const std::vector<u32>& which, bool at_once) {
    std::vector<u32> often;
    for (const u32 i : which) {
        const u64 name = asks_[i].view != 0 ? asks_[i].view : asks_[i].address;
        const u64 id = at_once ? held_[i].id : now_[i].id;
        Times& t = times_[name];
        if (t.id != id || asked_ - t.last > Within) t = {.id = id};
        t.last = asked_;
        if (++t.n >= Often || at_once) often.push_back(i), times_.erase(name);
    }
    if (often.empty()) return;
    for (const DrawSet::Member& m : set.members) {
        if (std::any_of(m.reads.begin(), m.reads.end(), [&](u32 r) { return std::find(often.begin(), often.end(), r) != often.end(); })) rejected_.push_back(m.name), n.rejected.fetch_add(1, std::memory_order_relaxed), (!at_once ? n.sent_changing : std::any_of(m.reads.begin(), m.reads.end(), [&](u32 r) { return r < held_.size() && !held_[r].there; }) ? n.sent_not_there : n.sent_not_watchable).fetch_add(1, std::memory_order_relaxed);
    }
}
shadow::LayerBook::Use Layer::Decide(u64 serial, u64 number, u64 label, const DrawSet& set, Fill& fill) {
    using Use = shadow::LayerBook::Use;
    const std::scoped_lock lock{m_};
    asked_ = serial;
    std::vector<std::pair<u64, u64>> writes;
    {
        const std::scoped_lock seen{g_seen.m};
        writes.swap(g_seen.writes);
    }
    if (forget_.exchange(false, std::memory_order_relaxed)) book_.Forget();
    const auto unchanged = [&](u64 since) {
        if (asks_.size() != set.buffers.size() + set.textures.size()) return false;
        now_.resize(asks_.size()), Core::Vkb::PeekContents(asks_, now_);
        std::vector<u32> which;
        bool silent = false;
        for (u32 i = 0; i < asks_.size(); ++i) {
            const auto &was = held_[i], &is = now_[i];
            if (!is.there || !is.watchable || is.id != was.id || is.handle != was.handle || is.offset != was.offset || is.stamp > since) {
                which.push_back(i);
                (!is.there || is.id != was.id ? n.other_object : !is.watchable || is.handle != was.handle || is.offset != was.offset ? n.moved : asks_[i].view != 0 ? n.written_texture : n.written_buffer).fetch_add(1, std::memory_order_relaxed);
            } else if (std::any_of(writes.begin(), writes.end(), [&](const auto& w) { return w.first == making_ && w.second == is.handle; })) {
                which.push_back(i), silent = true; // (recorded behind the fill, and nobody had announced it)
            }
        }
        if (silent) n.unannounced.fetch_add(1, std::memory_order_relaxed);
        Changed(set, which, false);
        return which.empty();
    };
    const auto watched = [&] {
        asks_.clear();
        for (const DrawSet::Buffer& b : set.buffers) asks_.push_back({.address = b.at.address, .size = b.at.bytes});
        for (const DrawSet::Texture& t : set.textures) asks_.push_back({.view = t.view});
        held_.resize(asks_.size()), Core::Vkb::PeekContents(asks_, held_);
        std::vector<u32> which;
        for (u32 i = 0; i < asks_.size(); ++i) if (!held_[i].there || !held_[i].watchable) which.push_back(i);
        Changed(set, which, true);
        return which.empty();
    };
    const u64 before = book_.Rewritten();
    const Use use = book_.Decide(serial, number, label, unchanged, watched);
    n.rewritten.fetch_add(book_.Rewritten() - before, std::memory_order_relaxed);
    (use == Use::Copy ? n.copied : use == Use::Make ? n.made : n.drawn).fetch_add(1, std::memory_order_relaxed);
    if (use == Use::Make) {
        fill.number = ++making_, fill.handles.clear();
        for (const auto& h : held_) fill.handles.push_back(h.handle);
        std::sort(fill.handles.begin(), fill.handles.end()), fill.handles.erase(std::unique(fill.handles.begin(), fill.handles.end()), fill.handles.end());
    }
    return use;
}
void Layer::Watch(Fill&& fill) {
    g_seen.fill.store(fill.number, std::memory_order_relaxed);
    VStream::WatchWrites(std::move(fill.handles), &SeenWrite);
}
std::vector<shadow::StillLayer::Name> Layer::TakeRejected() {
    const std::scoped_lock lock{m_};
    return std::exchange(rejected_, {});
}
} // namespace Core::ShadowOwn
