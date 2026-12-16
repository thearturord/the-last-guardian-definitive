// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_scene/hidden.h"
#include <algorithm>
#include <utility>

namespace shadow {
namespace {
u64 NameOf(const Packet& p) {
    return u64{p.instance.index} << 32 | p.section;
}
/// Its vertices and instances are the same every frame as far as the packet tells
bool CanBeStill(const Packet& p) {
    return !p.posed && p.source == DrawSource::Single;
}
} // namespace

void HiddenSections::Break() {
    for (auto& [name, s] : sections_) s.hidden = false;
    n_.broken += n_.holds ? 1 : 0;
    n_.holds = false, n_.hidden = 0, n_.witnesses = 0, witnesses_.clear(), broken_at_ = frame_;
    resting_.clear(), resting_sections_.clear();
}
bool HiddenSections::Due(u32 still, u32 fresh) const {
    return open_.number == 0 && still != 0 && (n_.holds ? frame_ - measured_at_ >= o_.again || fresh >= o_.growth : frame_ - broken_at_ >= o_.still);
}
const std::unordered_map<u32, Key>& HiddenSections::Resting() const {
    static const std::unordered_map<u32, Key> none;
    return n_.holds && !want_whole_ ? resting_ : none;
}

HiddenSections::Outcome HiddenSections::Apply(Pass& pass, bool can_measure, std::span<const Key> resting) {
    ++frame_;
    Outcome out;
    if (!(viewport_ == pass.viewport) || !(light_ == pass.light)) { // (the light's matrix is in every packet)
        sections_.clear(), Break(), open_ = {}, viewport_ = pass.viewport, light_ = pass.light;
    }
    u32 still = 0, fresh = 0;
    const auto is_still = [&](const Section& s) { return CanBeStill(s.packet) && frame_ - s.since >= o_.still; };
    for (const Packet& p : pass.packets) {
        Section& s = sections_[NameOf(p)];
        if (s.seen + 1 != frame_ || !(s.packet == p)) {
            if (s.hidden) resting_.erase(s.packet.instance.index), resting_sections_.erase(s.packet.instance.index);
            s.packet = p, s.since = frame_, s.hidden = false;
        }
        s.seen = frame_;
        if (is_still(s)) ++still, fresh += s.asked != s.since;
    }
    for (const Key& k : resting) {
        const auto it = resting_.find(k.index);
        const auto names = resting_sections_.find(k.index);
        if (!n_.holds || it == resting_.end() || !(it->second == k) || names == resting_sections_.end()) {
            out.again = true;
            break;
        }
        for (const u64 name : names->second) {
            const auto known = sections_.find(name);
            if (known == sections_.end() || known->second.seen + 1 != frame_) { // (it was away: the caller cannot know that it is the same)
                out.again = true;
                break;
            }
            Section& s = known->second;
            s.seen = frame_, ++still, ++out.left_out, out.left_out_indices += s.packet.index_count;
        }
    }
    n_.still = still;
    if (n_.holds) {
        for (const u64 w : witnesses_) {
            const auto it = sections_.find(w);
            if (it != sections_.end() && it->second.seen == frame_ && it->second.since <= held_from_) continue;
            Break();
            break;
        }
    }
    if (out.again || (!resting.empty() && !n_.holds)) { // (the same frame once more: what was seen is not seen twice)
        for (auto& [name, s] : sections_) if (s.seen == frame_) --s.seen;
        --frame_;
        out = {}, out.again = true;
        return out;
    }
    if (sections_.size() > 2 * pass.packets.size() + 64) std::erase_if(sections_, [&](const auto& x) { return x.second.seen != frame_; });

    want_whole_ = can_measure && Due(still, fresh);
    if (want_whole_ && resting.empty()) {
        want_whole_ = false;
        open_.number = out.measure = ++number_, open_.frame = measured_at_ = frame_, open_.sections.clear(), open_.opaque.clear();
        std::vector<Packet> order, rest;
        order.reserve(2 * pass.packets.size());
        for (Packet& p : pass.packets) {
            const bool opaque = !IsCutout(p.variant) && is_still(sections_.at(NameOf(p)));
            (opaque ? order : rest).push_back(p);
        }
        for (const Packet& p : pass.packets) {
            if (!is_still(sections_.at(NameOf(p))) || open_.sections.size() >= o_.probes) continue;
            Section& s = sections_.at(NameOf(p));
            s.asked = s.since;
            open_.sections.push_back(NameOf(p)), open_.opaque.push_back(!IsCutout(p.variant));
            order.push_back(p), order.back().probe = static_cast<u32>(open_.sections.size());
        }
        order.insert(order.end(), std::make_move_iterator(rest.begin()), std::make_move_iterator(rest.end()));
        pass.packets = std::move(order);
        out.probes = static_cast<u32>(open_.sections.size()), ++n_.measured;
        return out; // (all of it is drawn: what was hidden is measured again too)
    }
    if (n_.holds) {
        std::erase_if(pass.packets, [&](const Packet& p) {
            if (!sections_.at(NameOf(p)).hidden) return false;
            ++out.left_out, out.left_out_indices += p.index_count;
            return true;
        });
    }
    return out;
}
void HiddenSections::Deliver(u64 measure, std::span<const u32> samples) {
    if (measure == 0 || measure != open_.number) return;
    const Measured m = std::exchange(open_, {});
    if (samples.size() != m.sections.size()) {
        ++n_.dropped;
        return;
    }
    ++n_.delivered;
    for (auto& [name, s] : sections_) s.hidden = false;
    witnesses_.clear(), n_.hidden = 0;
    for (std::size_t i = 0; i < m.sections.size(); ++i) {
        if (samples[i] != 0) {
            if (m.opaque[i]) witnesses_.push_back(m.sections[i]);
            continue;
        }
        const auto it = sections_.find(m.sections[i]);
        if (it == sections_.end() || it->second.since > m.frame || it->second.seen != frame_) continue; // (it changed while the answer was on its way)
        it->second.hidden = true, ++n_.hidden;
    }
    resting_.clear(), resting_sections_.clear();
    std::unordered_map<u32, bool> all;
    for (const auto& [name, s] : sections_) {
        if (s.seen != frame_) continue;
        const u32 i = s.packet.instance.index;
        all.try_emplace(i, true).first->second &= s.hidden;
        if (s.hidden) resting_[i] = s.packet.instance, resting_sections_[i].push_back(name);
    }
    for (const auto& [i, whole] : all) if (!whole) resting_.erase(i), resting_sections_.erase(i);
    n_.holds = true, n_.witnesses = static_cast<u32>(witnesses_.size()), held_from_ = m.frame; // (the next Apply checks the witnesses before anything is left out)
}
void HiddenSections::Drop(u64 measure) {
    if (measure != 0 && measure == open_.number) open_ = {}, ++n_.dropped;
}
} // namespace shadow
