// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_scene/still.h"
#include <algorithm>
#include <cstring>
#include <utility>

namespace shadow {
namespace {
/// Its vertices and instances are the same every frame as far as the packet tells
bool CanBeStill(const Packet& p) {
    return !p.posed && p.source == DrawSource::Single && p.probe == 0;
}
template <class T>
bool Bits(const T& a, const T& b) {
    static_assert(std::is_trivially_copyable_v<T>);
    return std::memcmp(&a, &b, sizeof a) == 0;
}
bool Same(const PassFacts& a, const PassFacts& b) {
    if (a.camera.has_value() != b.camera.has_value()) return false;
    if (a.camera && !(Bits(a.camera->view, b.camera->view) && Bits(a.camera->projection, b.camera->projection) && Bits(a.camera->eye, b.camera->eye) && Bits(a.camera->view_projection, b.camera->view_projection))) return false;
    for (std::size_t i = 0; i < a.depth.raster.size(); ++i) {
        const RasterState &x = a.depth.raster[i], &y = b.depth.raster[i];
        if (x.cull != y.cull || !Bits(x.bias_constant, y.bias_constant) || !Bits(x.bias_slope, y.bias_slope)) return false;
    }
    return Bits(a.clip_from_world, b.clip_from_world) && Bits(a.second_reference, b.second_reference) && a.sampler == b.sampler && a.depth.compare == b.depth.compare &&
           a.depth.write == b.depth.write && a.depth.depth_clip == b.depth.depth_clip && a.depth.front == b.depth.front && a.atlas == b.atlas && a.size == b.size;
}
} // namespace

void StillLayer::Drop() {
    for (const u64 m : members_) {
        if (const auto it = sections_.find(m); it != sections_.end()) it->second.member = false;
    }
    members_.clear(), resting_.clear(), resting_sections_.clear();
    n_.holds = false, n_.members = 0, n_.indices = 0, lost_ = false;
}
void StillLayer::Forget() {
    n_.forgotten += n_.holds;
    Drop(), sections_.clear();
}
void StillLayer::Reject(std::span<const u64> sections) {
    for (const u64 name : sections) {
        const auto it = sections_.find(name);
        if (it == sections_.end()) continue;
        it->second.shunned = frame_ + o_.shun, lost_ = lost_ || it->second.member;
        if (it->second.member) resting_.erase(static_cast<u32>(name >> 32)), resting_sections_.erase(static_cast<u32>(name >> 32)); // (described again from now on)
        it->second.member = false;
    }
}

StillLayer::Outcome StillLayer::Apply(Pass& pass, const PassFacts& facts, std::span<const Key> resting, const std::function<bool(const Packet&)>& may_join) {
    Outcome out;
    const bool same = Same(facts, facts_);
    // the resting ones first: nothing is noted before it is known that the pass is complete
    out.again = !same && !resting.empty();
    for (const Key& k : resting) {
        const auto it = resting_.find(k.index);
        const auto names = resting_sections_.find(k.index);
        out.again = out.again || it == resting_.end() || !(it->second == k) || names == resting_sections_.end() || // (away for a frame: not known to be the same)
                    !std::all_of(names->second.begin(), names->second.end(), [&](u64 name) { const auto s = sections_.find(name); return s != sections_.end() && s->second.seen == frame_; });
    }
    if (out.again) return out;
    ++frame_;
    if (!same) n_.forgotten += n_.holds, Drop(), sections_.clear(), facts_ = facts;
    u32 order = 0;
    u64 whole = 0;
    for (const Packet& p : pass.packets) {
        Section& s = sections_[NameOf(p)];
        if (s.seen + 1 != frame_ || !(s.packet == p)) lost_ = lost_ || s.member, s.member = false, s.packet = p, s.since = frame_;
        s.seen = frame_, s.order = order++, whole += p.index_count;
    }
    for (const Key& k : resting) {
        for (const u64 name : resting_sections_.at(k.index)) {
            Section& s = sections_.at(name);
            s.seen = frame_, whole += s.packet.index_count;
        }
    }
    std::erase_if(members_, [&](u64 name) {
        const auto it = sections_.find(name);
        if (it != sections_.end() && it->second.member && it->second.seen == frame_) return false;
        if (it != sections_.end()) it->second.member = false;
        lost_ = true;
        return true;
    });
    const auto waits = [&](const Section& s) { return s.seen == frame_ && !s.member && CanBeStill(s.packet) && frame_ - s.since >= o_.still && frame_ >= s.shunned; };
    u64 waiting = 0;
    for (const Packet& p : pass.packets) {
        if (const Section& s = sections_.at(NameOf(p)); waits(s)) waiting += p.index_count;
    }
    const bool rested = frame_ - made_at_ >= o_.pause || made_at_ == 0;
    const bool grown = n_.holds && !lost_ && rested && waiting * 100 >= u64{o_.growth} * n_.indices && waiting != 0;
    if (n_.holds ? lost_ || grown : waiting != 0 && rested) {
        n_.lost_members += n_.holds && lost_, n_.grown += grown;
        std::vector<std::pair<u32, u64>> in;
        u64 indices = 0;
        for (auto& [name, s] : sections_) {
            if (!(s.seen == frame_ && s.member) && !waits(s)) continue;
            if (may_join && !may_join(s.packet)) {
                s.member = false, s.shunned = frame_ + o_.retry;
                continue;
            }
            in.emplace_back(s.order, name), indices += s.packet.index_count;
        }
        Drop(), made_at_ = frame_;
        n_.too_small += !in.empty() && indices * 100 < u64{o_.least} * whole;
        if (!in.empty() && indices * 100 >= u64{o_.least} * whole) {
            std::sort(in.begin(), in.end());
            out.made = true;
            out.still.stamp = pass.stamp, out.still.light = pass.light, out.still.target = pass.target, out.still.viewport = pass.viewport, out.still.clear_depth = pass.clear_depth;
            for (const auto& [at, name] : in) {
                Section& s = sections_.at(name);
                s.member = true, members_.push_back(name), out.still.packets.push_back(s.packet);
            }
            std::unordered_map<u32, bool> all;
            for (const auto& [name, s] : sections_) {
                if (s.seen != frame_) continue;
                all.try_emplace(s.packet.instance.index, true).first->second &= s.member;
                if (s.member) resting_[s.packet.instance.index] = s.packet.instance, resting_sections_[s.packet.instance.index].push_back(name);
            }
            for (const auto& [i, full] : all) if (!full) resting_.erase(i), resting_sections_.erase(i);
            ++number_, ++n_.made, n_.holds = true, n_.members = static_cast<u32>(members_.size()), n_.indices = indices;
        }
    }
    lost_ = false;
    if (sections_.size() > 2 * pass.packets.size() + 2 * members_.size() + 64) std::erase_if(sections_, [&](const auto& x) { return x.second.seen != frame_ && frame_ >= x.second.shunned; });
    if (!n_.holds) {
        // (an instance that rested is not in the pass: without a layer it has to be)
        for (const Key& k : resting) {
            for (const auto& [name, s] : sections_) if (s.packet.instance == k && s.seen == frame_) pass.packets.push_back(s.packet);
        }
        return out;
    }
    std::erase_if(pass.packets, [&](const Packet& p) { return sections_.at(NameOf(p)).member; });
    for (const Key& k : resting) { // (a member refused by `may_join` while its instance rested)
        if (resting_.contains(k.index)) continue;
        for (const auto& [name, s] : sections_) if (s.packet.instance == k && s.seen == frame_ && !s.member) pass.packets.push_back(s.packet);
    }
    pass.keep = true, out.layer = number_, out.left_out = n_.members, out.left_out_indices = n_.indices;
    return out;
}
} // namespace shadow
