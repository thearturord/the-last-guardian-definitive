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
    for (auto& [name, s] : sections_) s.hidden = false, s.unseen = 0;
    n_.broken += n_.holds ? 1 : 0;
    n_.holds = false, n_.hidden = 0, n_.witnesses = 0, witnesses_.clear(), broken_at_ = frame_, unsure_ = false;
    resting_.clear(), resting_sections_.clear();
}
bool HiddenSections::Due(u32 still, u32 fresh) const {
    const u64 ago = frame_ - measured_at_;
    return open_.number == 0 && n_.contradicted == 0 && still != 0 && (n_.holds ? ago >= o_.again || fresh >= o_.growth || (unsure_ && ago >= o_.confirm) : frame_ - broken_at_ >= o_.still);
}
const std::unordered_map<u32, Key>& HiddenSections::Resting() const {
    static const std::unordered_map<u32, Key> none;
    return n_.holds && !want_whole_ ? resting_ : none;
}

HiddenSections::Outcome HiddenSections::Apply(Pass& pass, bool can_measure, std::span<const Key> resting, const Contents& contents) {
    ++frame_;
    Outcome out;
    if (!(viewport_ == pass.viewport) || !(light_ == pass.light)) { // (the light's matrix is in every packet)
        sections_.clear(), Break(), open_ = {}, viewport_ = pass.viewport, light_ = pass.light;
    }
    u32 still = 0, fresh = 0;
    // the contents: of what can be still in the pass, then of what rests
    asked_.clear();
    for (const Packet& p : pass.packets) if (CanBeStill(p)) asked_.push_back(&p);
    for (const Key& k : resting) {
        if (const auto names = resting_sections_.find(k.index); names != resting_sections_.end()) {
            for (const u64 name : names->second) if (const auto it = sections_.find(name); it != sections_.end()) asked_.push_back(&it->second.packet);
        }
    }
    answers_.assign(asked_.size(), 1);
    if (contents) contents(asked_, answers_);
    std::size_t next = 0;
    const auto is_still = [&](const Section& s) { return s.content != 0 && CanBeStill(s.packet) && frame_ - s.since >= o_.still; };
    const auto another = [&](Section& s) {
        if (s.hidden) resting_.erase(s.packet.instance.index), resting_sections_.erase(s.packet.instance.index);
        s.since = frame_, s.hidden = false, s.unseen = 0;
    };
    for (const Packet& p : pass.packets) {
        Section& s = sections_[NameOf(p)];
        const u64 content = CanBeStill(p) ? answers_[next++] : 0;
        if (s.seen + 1 != frame_ || !(s.packet == p)) {
            another(s), s.packet = p, s.content = content;
        } else if (s.content != content) {
            another(s), s.content = content, ++n_.rewritten;
        }
        s.seen = frame_;
        if (is_still(s)) ++still, fresh += s.asked != s.since;
    }
    for (const Key& k : resting) {
        if (out.again) break;
        const auto it = resting_.find(k.index);
        const auto names = resting_sections_.find(k.index);
        if (!n_.holds || it == resting_.end() || !(it->second == k) || names == resting_sections_.end()) {
            out.again = true;
            break;
        }
        const std::vector<u64> all = names->second; // (one whose contents changed takes the entry away)
        for (const u64 name : all) {
            const auto known = sections_.find(name);
            if (known == sections_.end() || known->second.seen + 1 != frame_) { // (it was away: the caller cannot know that it is the same)
                out.again = true;
                break;
            }
            Section& s = known->second;
            if (const u64 content = answers_[next++]; s.content != content) {
                another(s), s.content = content, ++n_.rewritten, out.again = true;
                break;
            }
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
        u32 room = o_.probes;
        for (Packet& p : pass.packets) { // (one there is no query for is no witness, so it may hide nothing either: it is drawn with the rest)
            const bool asked = is_still(sections_.at(NameOf(p))) && room != 0;
            room -= asked;
            (asked && !IsCutout(p.variant) ? order : rest).push_back(p);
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
    witnesses_.clear(), n_.hidden = 0, unsure_ = false;
    for (std::size_t i = 0; i < m.sections.size(); ++i) {
        const auto it = sections_.find(m.sections[i]);
        const bool same = it != sections_.end() && it->second.since <= m.frame && it->second.seen == frame_; // (it did not change while the answer was on its way)
        if (samples[i] != 0) {
            if (m.opaque[i]) witnesses_.push_back(m.sections[i]);
            if (same && std::exchange(it->second.unseen, 0) != 0 && n_.contradicted++ == 0) n_.contradiction = it->second.packet.instance;
            continue;
        }
        if (!same) continue;
        Section& s = it->second;
        s.hidden = ++s.unseen > (o_.confirm != 0 ? 1u : 0u), n_.hidden += s.hidden, unsure_ = unsure_ || !s.hidden;
    }
    if (n_.contradicted != 0) return Break(), resting_.clear(), resting_sections_.clear();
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
