// SPDX-License-Identifier: GPL-2.0-or-later
// takeover: when a producer (the game) may stop preparing objects for a pass that is ours. Shared by the shadow and the geometry passes; nothing in it knows either.
//   before   the pass was ours StreakToTake times in a row, and every object of the producer's list is one we planned in the state it is in now
//   then     only what other passes read is still prepared; the rest is named, so that it can be prepared after all
//   until    the producer lets go of its scene: a frame that turns out otherwise is completed there. Later nobody can
#pragma once
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace render {
inline constexpr std::uint32_t StreakToTake = 30;

struct Asked {
    std::uint32_t fresh{}, changed{}; ///< objects never planned, or planned in another state
    [[nodiscard]] bool AllKnown() const { return fresh == 0 && changed == 0; }
};
/// `object(i)`, `soon(i)`: the producer's list; `state(id)`: what the object is now. `Known` has `as` (that state when it was planned) and `prepare` (others read what the
/// producer prepares of it). `rest`, `left`: places in the list
template <class Known, class Object, class Soon, class State>
Asked Ask(const std::unordered_map<std::uint64_t, Known>& known, std::uint32_t count, Object&& object, Soon&& soon, State&& state, std::vector<std::uint32_t>& rest, std::vector<std::uint32_t>& left) {
    Asked a;
    rest.clear(), left.clear();
    for (std::uint32_t i = 0; i < count; ++i) {
        if (i + 8 < count) soon(i + 8);
        const std::uint64_t id = object(i);
        const auto it = known.find(id);
        if (it == known.end()) ++a.fresh;
        else if (!(it->second.as == state(id))) ++a.changed;
        else (it->second.prepare ? rest : left).push_back(i);
    }
    return a;
}
/// The last of `left` is prepared all the same, in its place: the producer's list is then never empty and ends with the batch it always ended with, and both are read later
inline void KeepLast(std::vector<std::uint32_t>& rest, std::vector<std::uint32_t>& left) {
    if (left.empty()) return;
    const std::uint32_t last = left.back();
    left.pop_back();
    auto at = rest.end();
    while (at != rest.begin() && *(at - 1) > last) --at;
    rest.insert(at, last);
}
} // namespace render
