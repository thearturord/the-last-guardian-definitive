// SPDX-License-Identifier: GPL-2.0-or-later
// coverage: what a replay has shown, program by program. Nothing another program did speaks for one; what was not there to be looked at is neither a success nor a failure, and says so.
#pragma once
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "common/types.h"

namespace coverage {
struct Seen { ///< of one program
    u64 captured{}, refused{}, equal{}, differ{}; ///< dispatches
    u64 reordered{};                              ///< of them: not bit-equal, shown to be the same but for an order nothing depends on (tile_lists.h); neither equal nor differ
    u64 changed{};                                ///< texels and bytes its dispatches changed in the game: 0: nothing was there to be compared
    std::set<std::string> felt, unfelt, zero;     ///< its inputs, by name: made zeros the result differs; it does not; they were zeros already (no control)
    u64 trials{}, restored{}; ///< independent dirty destination and dispatch omission pairs
};
struct InFrame { ///< one program in one frame
    std::string frame;          ///< its name, for the reader
    bool whole{};               ///< the recorder saw the frame to its end
    u64 came{}, kept{}, equal{}; ///< (equal: the reordered ones too)
};
enum class Verdict : u8 { Validated, Failed, Unavailable };
struct Judgement {
    Verdict verdict{};
    std::vector<std::string> why; ///< empty only for Validated
};
/// `came`: how many the recorder saw come by while it was asked for them; none: the capture does not say
/// `frames`: the captured frames, each with what this program did in it; a frame is lit only when all of its dispatches are there, so a sum over frames says too little
inline Judgement Judge(std::optional<u64> came, const Seen& s, const std::vector<InFrame>& frames) {
    Judgement j;
    const auto n = [](u64 v) { return std::to_string(v); };
    if (s.differ != 0) j.why.push_back(n(s.differ) + " of " + n(s.captured) + " differ");
    if (came && s.captured > *came) j.why.push_back("more kept (" + n(s.captured) + ") than came by (" + n(*came) + "): the counts cannot be right");
    if (s.equal + s.reordered + s.differ + s.refused != s.captured) j.why.push_back("not every kept dispatch was run");
    if (!j.why.empty()) return j.verdict = Verdict::Failed, j;
    if (!came) j.why.push_back("the capture does not say how many came by");
    else if (*came == 0) j.why.push_back("none came by while the capture ran");
    else if (s.captured < *came) j.why.push_back(n(*came - s.captured) + " of " + n(*came) + " that came by were not kept");
    if (s.refused != 0) j.why.push_back(n(s.refused) + " could not be run again");
    if (s.captured != 0 && s.equal + s.reordered != 0) {
        const bool both = s.trials == s.captured && s.restored == s.trials;
        if (s.trials && !both) j.why.push_back("a dirty destination or omitted dispatch was not caught in every frame");
        if (!both && s.changed == 0) j.why.push_back("its dispatches changed nothing: equal says nothing");
        if (!both && s.felt.empty()) j.why.push_back(s.unfelt.empty() ? "no control: all its inputs were zeros already" : "no input made zeros was noticed: the comparison is not shown to see anything");
    }
    if (frames.empty()) j.why.push_back("the capture does not say what came by in which frame");
    for (const InFrame& f : frames) {
        if (!f.whole) j.why.push_back(f.frame + " was not seen to its end");
        else if (f.came == 0) j.why.push_back(f.frame + " has none");
        else if (f.kept != f.came || f.equal != f.came) j.why.push_back(f.frame + ": " + n(f.came) + " came by, " + n(f.kept) + " kept, " + n(f.equal) + " equal");
    }
    j.verdict = j.why.empty() ? Verdict::Validated : Verdict::Unavailable;
    return j;
}
/// Validated: every expected one, and none beside them failed. Failed: any. Else unavailable
inline Verdict Whole(const std::set<std::string>& expected, const std::map<std::string, Judgement>& by) {
    bool all = !expected.empty();
    for (const auto& [program, j] : by) if (j.verdict == Verdict::Failed) return Verdict::Failed;
    for (const std::string& e : expected) if (const auto it = by.find(e); it == by.end() || it->second.verdict != Verdict::Validated) all = false;
    return all ? Verdict::Validated : Verdict::Unavailable;
}
} // namespace coverage
