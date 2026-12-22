// SPDX-License-Identifier: GPL-2.0-or-later
// hazards: what the commands recorded so far did to memory, and which kinds of later work already wait for it.
// A barrier orders some kinds of earlier work before some kinds of later work. If it serves every kind, what it covered is settled and can be forgotten. If it serves only
// some, it must be remembered for the others: the next command of another kind still needs a barrier of its own. (The rule of Granite's render graph, invalidated_in_stage.)
// Kinds are bits; the owner says which bits exist (`every`).
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <unordered_map>
#include <utility>
#include <vector>

namespace render {
/// The same questions asked of a flat table: no node made and freed for every resource at every barrier. A resource whose ranges are all gone stays in the table, empty, until there
/// are many of them. Gives the same answers as the map it stands in for (tests/render_core: both asked the same random questions)
template <typename Ranges>
class FlatSet {
public:
    [[nodiscard]] const Ranges* Find(std::uint64_t handle) const {
        if (used_ == 0) return nullptr;
        for (std::size_t at = Home(handle);; at = (at + 1) & (slots_.size() - 1)) {
            const Slot& s = slots_[at];
            if (s.stamp != stamp_) return nullptr;
            if (s.handle == handle) return entries_[s.place].second.empty() ? nullptr : &entries_[s.place].second;
        }
    }
    Ranges& Get(std::uint64_t handle) {
        if (slots_.size() < 2 * (used_ + 1)) Build(std::max<std::size_t>(256, 2 * slots_.size()));
        std::size_t at = Home(handle);
        for (; slots_[at].stamp == stamp_; at = (at + 1) & (slots_.size() - 1)) {
            if (slots_[at].handle == handle) return entries_[slots_[at].place].second;
        }
        if (used_ == entries_.size()) entries_.emplace_back();
        entries_[used_].first = handle, entries_[used_].second.clear();
        slots_[at] = {handle, stamp_, static_cast<std::uint32_t>(used_)};
        return entries_[used_++].second;
    }
    template <typename F>
    void EachThenDropEmpty(F&& f) {
        std::size_t live = 0;
        for (std::size_t i = 0; i < used_; ++i) {
            if (!entries_[i].second.empty()) f(entries_[i].second);
            live += entries_[i].second.empty() ? 0 : 1;
        }
        if (live == 0) return Clear();
        if (used_ < 2 * live + 32) return;
        for (std::size_t i = 0, to = 0; i < used_; ++i) {
            if (!entries_[i].second.empty()) std::swap(entries_[i], entries_[to++]);
        }
        used_ = live;
        Build(slots_.size());
    }
    void Clear() {
        used_ = 0;
        if (++stamp_ == 0) std::fill(slots_.begin(), slots_.end(), Slot{}), stamp_ = 1;
    }

private:
    struct Slot {
        std::uint64_t handle{};
        std::uint32_t stamp{}, place{};
    };
    [[nodiscard]] std::size_t Home(std::uint64_t handle) const { return (handle * 0x9e3779b97f4a7c15ull >> 32) & (slots_.size() - 1); }
    void Build(std::size_t size) {
        if (size != slots_.size()) slots_.assign(size, Slot{}), stamp_ = 1;
        else if (++stamp_ == 0) std::fill(slots_.begin(), slots_.end(), Slot{}), stamp_ = 1;
        for (std::size_t i = 0; i < used_; ++i) {
            std::size_t at = Home(entries_[i].first);
            while (slots_[at].stamp == stamp_) at = (at + 1) & (slots_.size() - 1);
            slots_[at] = {entries_[i].first, stamp_, static_cast<std::uint32_t>(i)};
        }
    }
    std::vector<Slot> slots_;
    std::vector<std::pair<std::uint64_t, Ranges>> entries_; ///< the first `used_`; those behind keep their memory
    std::size_t used_{};
    std::uint32_t stamp_{1};
};
class Outstanding {
public:
    using Kinds = std::uint8_t;
    static constexpr std::size_t MostRanges = 32; ///< of one resource; more become one
    struct Range {
        std::uint64_t b, e;
        Kinds by;        ///< the kinds of work that touched it
        Kinds served{};  ///< the kinds of later work that are already ordered behind all of them
    };
    /// The kinds of earlier work a command of kind `kind` has to wait for before it touches [b, e) of `handle` (0: none)
    [[nodiscard]] Kinds Touching(std::uint64_t handle, std::uint64_t b, std::uint64_t e, Kinds kind) const {
        const auto* ranges = Of(handle);
        if (ranges == nullptr) return 0;
        Kinds by = 0;
        for (const Range& r : *ranges) {
            if (b < r.e && r.b < e && (kind & ~r.served) != 0) by = static_cast<Kinds>(by | r.by);
        }
        return by;
    }
    void Note(std::uint64_t handle, std::uint64_t b, std::uint64_t e, Kinds kind) {
        auto& ranges = flat_ ? table_.Get(handle) : set_[handle];
        for (Range& r : ranges) {
            if (r.b <= b && e <= r.e) {
                r.by = static_cast<Kinds>(r.by | kind), r.served = 0; // (nobody waits for the new one yet)
                return;
            }
        }
        if (ranges.size() >= MostRanges) {
            Range all{b, e, kind, 0};
            for (const Range& r : ranges) all.b = std::min(all.b, r.b), all.e = std::max(all.e, r.e), all.by = static_cast<Kinds>(all.by | r.by);
            ranges.assign(1, all);
            return;
        }
        ranges.push_back(Range{b, e, kind, 0});
    }
    /// A barrier: later work of the kinds `to` waits for all earlier work of the kinds `from`
    void Barrier(Kinds from, Kinds to, Kinds every) {
        const auto settle = [&](std::vector<Range>& ranges) {
            std::erase_if(ranges, [&](Range& r) {
                if (to == every) {
                    r.by = static_cast<Kinds>(r.by & ~from);
                    return r.by == 0;
                }
                if ((r.by & ~from) == 0) r.served = static_cast<Kinds>(r.served | to); // (a range others touched too is not served: one barrier too many, never one too few)
                return r.served == every;
            });
        };
        if (flat_) return table_.EachThenDropEmpty(settle);
        for (auto it = set_.begin(); it != set_.end();) {
            settle(it->second);
            it = it->second.empty() ? set_.erase(it) : std::next(it);
        }
    }
    void Clear() { set_.clear(), table_.Clear(); }
    /// `flat`: the flat table from now on (forgets what is in it: only right after or in place of a Clear)
    void Clear(bool flat) { Clear(), flat_ = flat; }
    [[nodiscard]] const std::vector<Range>* Of(std::uint64_t handle) const {
        if (flat_) return table_.Find(handle);
        const auto it = set_.find(handle);
        return it == set_.end() ? nullptr : &it->second;
    }

private:
    std::unordered_map<std::uint64_t, std::vector<Range>> set_;
    FlatSet<std::vector<Range>> table_;
    bool flat_{};
};
} // namespace render
