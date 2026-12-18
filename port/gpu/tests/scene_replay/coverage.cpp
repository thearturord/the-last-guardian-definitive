// SPDX-License-Identifier: GPL-2.0-or-later
// The verdict of a replay (coverage.h): what must not pass, and what must
#include "coverage.h"
#include <cstdio>
#include "tile_lists.h"
using namespace coverage;
int main() {
    int checks = 0, failed = 0;
    const auto check = [&](bool ok, const char* what) { ++checks; if (!ok) ++failed, std::printf("FAIL %s\n", what); };
    const Seen good{.captured = 12, .equal = 12, .changed = 900, .felt = {"image 0"}, .unfelt = {"image 4"}, .zero = {"buffer 2"}};
    const std::vector<InFrame> two{{"frame 0", true, 6, 6, 6}, {"frame 1", true, 6, 6, 6}};
    const auto is = [&](std::optional<u64> came, const Seen& s, Verdict v, const char* what) { const auto j = Judge(came, s, two); check(j.verdict == v && j.why.empty() == (v == Verdict::Validated), what); };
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
    is(12, with([](Seen& s) { s.equal = 0, s.reordered = 12; }), Verdict::Validated, "all the same but for the order, and sensitive: validated");
    is(12, with([](Seen& s) { s.equal = 0, s.reordered = 11, s.differ = 1; }), Verdict::Failed, "one of them differs in more than the order: failed");
    is(12, with([](Seen& s) { s.equal = 0, s.reordered = 11; }), Verdict::Failed, "one of them was never run: failed");
    is(12, with([](Seen& s) { s.equal = 0, s.reordered = 12, s.felt.clear(); }), Verdict::Unavailable, "the same but for the order, no control noticed: unavailable");
    {
        const auto bytes = [](const std::vector<u32>& w) { std::vector<u8> b(w.size() * 4); std::memcpy(b.data(), w.data(), b.size()); return b; };
        const std::vector<u32> args{3, 1, 1, 2, 1, 1}, game{7, 8, 9, 50, 51, 4, 5, 60, 61, 62}; // (5 tiles; behind the lists: what was there before)
        const auto list = [&](const std::vector<u32>& ours, bool same, const char* what, std::vector<u32> a = {3, 1, 1, 2, 1, 1}) { check(tile_lists::ButForOrder(bytes(a), bytes(game), bytes(ours)).empty() == same, what); };
        list(game, true, "lists: the same");
        list({9, 7, 8, 50, 51, 5, 4, 60, 61, 62}, true, "lists: another order in each");
        list({9, 7, 7, 50, 51, 5, 4, 60, 61, 62}, false, "lists: one tile lost, another twice");
        list({9, 7, 6, 50, 51, 5, 4, 60, 61, 62}, false, "lists: another tile");
        list({9, 7, 4, 50, 51, 5, 8, 60, 61, 62}, false, "lists: two tiles in the wrong list");
        list({9, 7, 8, 51, 50, 5, 4, 60, 61, 62}, false, "lists: the order behind a list is not free");
        list({9, 7, 8, 50, 51, 5, 4, 60, 61, 63}, false, "lists: another word behind a list");
        list({9, 7, 8, 50, 51, 5, 4, 60, 61}, false, "lists: too short");
        list(game, false, "lists: not every tile", {3, 1, 1, 1, 1, 1});
        check(!tile_lists::ButForOrder(bytes(args), bytes({7, 7, 9, 50, 51, 4, 5, 60, 61, 62}), bytes({7, 7, 9, 50, 51, 4, 5, 60, 61, 62})).empty(), "lists: a tile twice in the game's own");
    }
    const auto frames = [&](auto&& f, const char* what) { auto x = two; f(x); check(Judge(12, good, x).verdict == Verdict::Unavailable, what); };
    frames([](auto& x) { x.clear(); }, "no frames: unavailable");
    frames([](auto& x) { x[1].whole = false; }, "a frame not seen to its end: unavailable");
    frames([](auto& x) { x[0].came = x[0].kept = x[0].equal = 12, x[1].came = x[1].kept = x[1].equal = 0; }, "all of them in one frame, none in the other: unavailable");
    frames([](auto& x) { x[1].kept = x[1].equal = 5; }, "one missing in one frame: unavailable");
    frames([](auto& x) { x[1].equal = 5; }, "one in one frame not run again: unavailable");
    const auto v = Judge(12, good, two), gone = Judge(0, {}, two), bad = Judge(12, with([](Seen& s) { s.equal = 0, s.differ = 12; }), two), blind = Judge(12, with([](Seen& s) { s.felt.clear(); }), two);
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
