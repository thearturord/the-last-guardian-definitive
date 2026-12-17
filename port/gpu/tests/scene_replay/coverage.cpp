// SPDX-License-Identifier: GPL-2.0-or-later
// The verdict of a replay (coverage.h): what must not pass, and what must
#include "coverage.h"
#include <cstdio>
using namespace coverage;
int main() {
    int checks = 0, failed = 0;
    const auto check = [&](bool ok, const char* what) { ++checks; if (!ok) ++failed, std::printf("FAIL %s\n", what); };
    const Seen good{.captured = 12, .equal = 12, .changed = 900, .felt = {"image 0"}, .unfelt = {"image 4"}, .zero = {"buffer 2"}};
    const auto is = [&](std::optional<u64> came, const Seen& s, Verdict v, const char* what) { const auto j = Judge(came, s); check(j.verdict == v && j.why.empty() == (v == Verdict::Validated), what); };
    const auto with = [&](auto&& f) { Seen s = good; f(s); return s; };
    is(12, good, Verdict::Validated, "all there, equal and sensitive: validated");
    is(0, {}, Verdict::Unavailable, "none came by: unavailable");
    is(std::nullopt, {}, Verdict::Unavailable, "a capture without counts and without the program: unavailable");
    is(std::nullopt, good, Verdict::Unavailable, "equal, but how many there were is not known: unavailable");
    is(13, good, Verdict::Unavailable, "one that came by was not kept: unavailable");
    is(11, good, Verdict::Failed, "more kept than came by: failed");
    is(12, with([](Seen& s) { s.equal = 11, s.refused = 1; }), Verdict::Unavailable, "one refused: unavailable");
    is(12, with([](Seen& s) { s.equal = 0, s.refused = 12; }), Verdict::Unavailable, "all refused: unavailable");
    is(12, with([](Seen& s) { s.equal = 11, s.differ = 1; }), Verdict::Failed, "one differs: failed");
    is(13, with([](Seen& s) { s.equal = 10, s.differ = 1, s.refused = 1; }), Verdict::Failed, "one differs, others are missing: failed all the same");
    is(12, with([](Seen& s) { s.equal = 11; }), Verdict::Failed, "one was never run: failed");
    is(12, with([](Seen& s) { s.changed = 0; }), Verdict::Unavailable, "nothing changed: unavailable");
    is(12, with([](Seen& s) { s.felt.clear(); }), Verdict::Unavailable, "no control noticed: unavailable");
    is(12, with([](Seen& s) { s.felt.clear(), s.unfelt.clear(); }), Verdict::Unavailable, "no control possible: unavailable");
    const auto v = Judge(12, good), gone = Judge(0, {}), bad = Judge(12, with([](Seen& s) { s.equal = 0, s.differ = 12; })), blind = Judge(12, with([](Seen& s) { s.felt.clear(); }));
    check(Whole({"a", "b"}, {{"a", v}, {"b", v}}) == Verdict::Validated, "all expected validated");
    check(Whole({"a", "b"}, {{"a", v}}) == Verdict::Unavailable, "an expected one that is not even mentioned");
    check(Whole({"a", "b"}, {{"a", v}, {"b", gone}}) == Verdict::Unavailable, "an expected one that never came");
    check(Whole({"a", "b"}, {{"a", v}, {"b", blind}}) == Verdict::Unavailable, "a sensitive one does not speak for a blind one");
    check(Whole({"a", "b"}, {{"a", v}, {"b", bad}}) == Verdict::Failed, "one failed");
    check(Whole({"a"}, {{"a", v}, {"c", bad}}) == Verdict::Failed, "one beside the expected ones failed");
    check(Whole({"a"}, {{"a", v}, {"c", gone}}) == Verdict::Validated, "one beside the expected ones is not needed");
    check(Whole({}, {}) == Verdict::Unavailable && Whole({}, {{"a", v}}) == Verdict::Unavailable, "nothing expected proves nothing");
    std::printf("%s coverage: %d checks, %d failed\n", failed == 0 ? "PASS" : "FAIL", checks, failed);
    return failed != 0;
}
