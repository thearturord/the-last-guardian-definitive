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
    u64 changed{};                                ///< texels and bytes its dispatches changed in the game: 0: nothing was there to be compared
    std::set<std::string> felt, unfelt, zero;     ///< its inputs, by name: made zeros the result differs; it does not; they were zeros already (no control)
};
enum class Verdict : u8 { Validated, Failed, Unavailable };
struct Judgement {
    Verdict verdict{};
    std::vector<std::string> why; ///< empty only for Validated
};
/// `came`: how many the recorder saw come by while it was asked for them; none: the capture does not say
inline Judgement Judge(std::optional<u64> came, const Seen& s) {
    Judgement j;
    const auto n = [](u64 v) { return std::to_string(v); };
    if (s.differ != 0) j.why.push_back(n(s.differ) + " of " + n(s.captured) + " differ");
    if (came && s.captured > *came) j.why.push_back("more kept (" + n(s.captured) + ") than came by (" + n(*came) + "): the counts cannot be right");
    if (s.equal + s.differ + s.refused != s.captured) j.why.push_back("not every kept dispatch was run");
    if (!j.why.empty()) return j.verdict = Verdict::Failed, j;
    if (!came) j.why.push_back("the capture does not say how many came by");
    else if (*came == 0) j.why.push_back("none came by while the capture ran");
    else if (s.captured < *came) j.why.push_back(n(*came - s.captured) + " of " + n(*came) + " that came by were not kept");
    if (s.refused != 0) j.why.push_back(n(s.refused) + " could not be run again");
    if (s.captured != 0 && s.equal != 0) {
        if (s.changed == 0) j.why.push_back("its dispatches changed nothing: equal says nothing");
        if (s.felt.empty()) j.why.push_back(s.unfelt.empty() ? "no control: all its inputs were zeros already" : "no input made zeros was noticed: the comparison is not shown to see anything");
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
