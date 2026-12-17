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
#include <vector>

namespace render {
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
        const auto it = set_.find(handle);
        if (it == set_.end()) return 0;
        Kinds by = 0;
        for (const Range& r : it->second) {
            if (b < r.e && r.b < e && (kind & ~r.served) != 0) by = static_cast<Kinds>(by | r.by);
        }
        return by;
    }
    void Note(std::uint64_t handle, std::uint64_t b, std::uint64_t e, Kinds kind) {
        auto& ranges = set_[handle];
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
        for (auto it = set_.begin(); it != set_.end();) {
            std::erase_if(it->second, [&](Range& r) {
                if (to == every) {
                    r.by = static_cast<Kinds>(r.by & ~from);
                    return r.by == 0;
                }
                if ((r.by & ~from) == 0) r.served = static_cast<Kinds>(r.served | to); // (a range others touched too is not served: one barrier too many, never one too few)
                return r.served == every;
            });
            it = it->second.empty() ? set_.erase(it) : std::next(it);
        }
    }
    void Clear() { set_.clear(); }
    [[nodiscard]] const std::vector<Range>* Of(std::uint64_t handle) const {
        const auto it = set_.find(handle);
        return it == set_.end() ? nullptr : &it->second;
    }

private:
    std::unordered_map<std::uint64_t, std::vector<Range>> set_;
};
} // namespace render
