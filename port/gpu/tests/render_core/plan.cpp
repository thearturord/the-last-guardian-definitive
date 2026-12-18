// SPDX-License-Identifier: GPL-2.0-or-later
// The frame planner against a judge of its own: the cave's chain, 1,000 random frames under every rule, and every barrier and wait taken away once.
#include <chrono>
#include "plan_cases.h"
namespace {
using namespace cases;
int g_checks = 0, g_failed = 0;
void Check(bool good, const std::string& what) {
    ++g_checks;
    if (!good && ++g_failed <= 12) std::printf("FAIL %s\n", what.c_str());
}
struct Totals { u64 frames, steps, barriers, waits, beside, dropped, caught, levels; } g{};
void One(const Case& f, const std::string& name) {
    const auto must = Must(f, true), direct = Must(f, false);
    for (const PlanRules rules : {PlanRules{true, false}, PlanRules{false, false}, PlanRules{true, true}, PlanRules{false, true}}) {
        const std::string what = name + (rules.keep_order ? ", order kept" : ", free order") + (rules.second_queue ? ", two queues" : "");
        const auto made = PlanFrame(f.passes, f.table, rules);
        if (!ok(made)) { Check(false, what + ": refused: " + std::get<Refusal>(made).detail); continue; }
        const FramePlan& p = std::get<FramePlan>(made);
        const std::string bad = Judge(f, p);
        Check(bad.empty(), what + ": " + bad);
        // what it says depends: never more than really meets, and all of it once followed through
        bool real = true, whole = true;
        auto said = std::vector<std::vector<bool>>(f.passes.size(), std::vector<bool>(f.passes.size()));
        for (u32 j = 0; j < f.passes.size(); ++j) for (const u32 a : p.needs[j].after) {
            real = real && direct[j][a - 1], said[j][a - 1] = true;
            for (u32 k = 0; k + 1 < a; ++k) if (said[a - 1][k]) said[j][k] = true;
        }
        for (u32 j = 0; j < f.passes.size(); ++j) whole = whole && said[j] == must[j];
        Check(real && whole, what + ": the dependencies are not the ones of the memory");
        u32 beside = 0, before = 0;
        std::array<int, 2> last{-1, -1};
        bool kept = true;
        for (const PlanStep& s : p.steps) {
            beside += s.lane == Lane::Compute;
            if (s.lane == Lane::Compute) Check(rules.second_queue && f.passes[s.pass].beside, what + ": on the second queue without leave");
            kept = kept && static_cast<int>(s.pass) > last[static_cast<std::size_t>(s.lane)], last[static_cast<std::size_t>(s.lane)] = static_cast<int>(s.pass);
            before += static_cast<u32>(s.before.size());
        }
        Check(!rules.keep_order || kept, what + ": the order was not kept");
        Check(before == p.barriers, what + ": the barriers are counted wrong");
        ++g.frames, g.steps += p.steps.size(), g.barriers += p.barriers, g.waits += p.cuts, g.beside += beside, g.levels += p.levels;
        // none too many, and the judge sees each one that is gone
        for (std::size_t s = 0; s < p.steps.size(); ++s) {
            for (std::size_t b = 0; b < p.steps[s].before.size(); ++b) {
                FramePlan less = p;
                less.steps[s].before.erase(less.steps[s].before.begin() + static_cast<std::ptrdiff_t>(b));
                const bool caught = !Judge(f, less).empty();
                ++g.dropped, g.caught += caught;
                if (!caught) std::printf("not needed: %s: barrier %zu in front of %s\n", what.c_str(), b, f.passes[p.steps[s].pass].name.c_str());
            }
            if (p.steps[s].waits.empty()) continue;
            FramePlan less = p;
            less.steps[s].waits.clear();
            const bool caught = !Judge(f, less).empty();
            ++g.dropped, g.caught += caught;
            Check(caught, what + ": the wait of " + f.passes[p.steps[s].pass].name + " is not needed");
        }
    }
}
/// Several frames in a row: nothing may be missing in the whole. Then the hand-over is taken away: what the cuts went through has to be missed. And one barrier or wait at a time
struct Cuts { u64 frames, waits, crossed, blind_seen, blind, dropped, needed; } cuts{};
Seams g_seams{};
void One(const Case& f, const std::vector<std::size_t>& cut, const std::string& name, bool take_away) {
    for (const PlanRules rules : {PlanRules{true, false}, PlanRules{false, false}, PlanRules{true, true}, PlanRules{false, true}}) {
        const std::string what = name + (rules.keep_order ? ", order kept" : ", free order") + (rules.second_queue ? ", two queues" : "");
        std::string no;
        const FramePlan p = Joined(f, cut, rules, true, no, false, &g_seams);
        Check(no.empty(), what + ": refused: " + no);
        if (!no.empty()) continue;
        const std::string bad = Judge(f, p);
        Check(bad.empty(), what + ": " + bad), ++cuts.frames;
        // does anything go over a cut at all? Then a plan that does not know the frames before it must be caught
        const auto must = Must(f, false);
        bool over = false;
        for (const std::size_t at : cut) for (std::size_t j = at; j < f.passes.size(); ++j) for (std::size_t i = 0; i < at; ++i) over = over || must[j][i];
        const FramePlan blind = Joined(f, cut, rules, false, no);
        if (over) ++cuts.blind, cuts.blind_seen += !Judge(f, blind).empty();
        cuts.crossed += over;
        for (const PlanStep& s : p.steps) cuts.waits += !s.waits.empty();
        (void)Joined(f, cut, rules, true, no, true);
        Check(no.empty(), what + ", reads finished: " + no);
        for (std::size_t s = 0; take_away && s < p.steps.size(); ++s) for (std::size_t b = 0; b < p.steps[s].before.size() + p.steps[s].waits.size(); ++b) {
            FramePlan less = p;
            if (b < p.steps[s].before.size()) less.steps[s].before.erase(less.steps[s].before.begin() + static_cast<std::ptrdiff_t>(b));
            else less.steps[s].waits.clear();
            ++cuts.dropped, cuts.needed += !Judge(f, less).empty();
        }
    }
}
void Several(const Case& f, u32 seed) {
    if (f.passes.size() < 2) return;
    std::mt19937 rng{seed};
    std::vector<std::size_t> cut;
    for (std::size_t i = 1; i < f.passes.size(); ++i) if (rng() % 3 == 0) cut.push_back(i);
    if (cut.empty()) cut.push_back(1 + rng() % (f.passes.size() - 1));
    One(f, cut, "frames, random " + std::to_string(seed), seed <= 60);
}
/// Two frames and what may change between them
void Between() {
    using enum Stage;
    const auto at = [](u64 frame, u64 allocation, u64 base, u64 storage, u32 generation, bool image = false) {
        ResourceTable t{{1, frame, 1}};
        const Key k{1, 1, generation, Kind::Resource};
        t.Set({.resource = k, .content = 1, .storage = storage, .lease = std::make_shared<Backing>(Backing{allocation, base, 1024, storage}), .image = image, .provenance = Provenance::EngineImport, .mips = image ? 1u : 0u, .layers = image ? 1u : 0u});
        return std::pair{t, k};
    };
    const auto use = [](Key k, Stage s, bool write, bool keeps = false) { return PassDecl{"p", {{k, s, write, {}, keeps}}}; };
    const auto plan = [&](const std::pair<ResourceTable, Key>& t, Stage s, bool write, const Carried& left = {}, bool keeps = false, PlanRules rules = {}, bool beside = false) {
        std::vector<PassDecl> p{use(t.second, s, write, keeps)};
        p[0].beside = beside;
        if (beside) p.push_back({"other work", {}});
        const auto r = PlanFrame(p, t.first, rules, left);
        Check(ok(r), "between: planned");
        return ok(r) ? std::get<FramePlan>(r) : FramePlan{};
    };
    const auto orders = [](const FramePlan& p) { return p.steps[0].before.size(); };
    const auto named = [](const FramePlan& p) { return p.steps[0].before.size() == 1 && p.steps[0].before[0].resource.valid(); };
    const auto first = at(1, 7, 0, 1, 1), second = at(2, 7, 0, 1, 1);
    const FramePlan reads = plan(first, Vertex, false), writes = plan(first, Compute, true);
    // in place: the next frame writes what this one's draws still read
    { const auto p = plan(second, Compute, true, reads.after); Check(orders(p) == 1 && (p.steps[0].before[0].from & Work(Vertex, false)) != 0, "between: a write in place waits for the last frame's reads"); }
    Check(orders(plan(second, Compute, true)) == 0, "between: without the hand-over nobody would know");
    { Carried done = reads.after; done.Finished(Lane::Graphics, 1); Check(orders(plan(second, Compute, true, done)) == 0, "between: a read the device has finished holds nobody up"); }
    { Carried done = reads.after; done.Finished(Lane::Graphics, 0), done.Finished(Lane::Compute, 1); Check(orders(plan(second, Compute, true, done)) == 1, "between: another frame or queue that is finished changes nothing"); }
    { Carried done = writes.after; done.Finished(Lane::Graphics, 1); Check(orders(plan(second, Vertex, false, done)) == 1, "between: a finished write still has to be shown"); }
    // what was shown once is not shown again, until it is written again
    const FramePlan shown = plan(second, Vertex, false, writes.after);
    Check(named(shown), "between: the last frame's write is shown to this frame's reads");
    Check(orders(plan(at(3, 7, 0, 1, 1), Vertex, false, shown.after)) == 0, "between: and not again in the frame after");
    Check(orders(plan(at(3, 7, 0, 1, 1), Pixel, false, shown.after)) == 1, "between: but to another kind of reader");
    Check(orders(plan(at(3, 7, 0, 1, 1), Compute, true, shown.after)) != 0, "between: and a write waits for it");
    // renamed: other memory under the same name. The same memory under another name
    Check(orders(plan(at(2, 8, 0, 2, 1), Compute, true, reads.after)) == 0, "between: renamed storage waits for nothing of the old one");
    { const auto p = plan(at(2, 7, 0, 2, 2), Compute, true, reads.after); Check(orders(p) == 1 && !named(p), "between: another resource at the same address waits, for all memory"); }
    { const auto p = plan(at(2, 7, 512, 2, 1), Compute, true, reads.after); Check(orders(p) == 1 && !named(p), "between: moved within its memory, half over its old place"); }
    Check(orders(plan(at(2, 7, 1024, 2, 2), Compute, true, reads.after)) == 0, "between: the memory beside it");
    // a picture one frame leaves and the next one builds on
    const FramePlan drawn = plan(at(1, 9, 0, 1, 1, true), ColorTarget, true);
    Check(named(plan(at(2, 9, 0, 1, 1, true), Compute, true, drawn.after, true)), "between: drawing onto the last frame's picture waits for it, by name");
    // nobody knows
    { const std::vector<PassDecl> p{{.name = "?", .unknown = true}}; const auto r = PlanFrame(p, first.first, {}, reads.after); Check(ok(r) && std::get<FramePlan>(r).after.uses.size() == 1, "between: an undeclared pass stands for all before it");
      if (ok(r)) { const auto q = plan(second, Vertex, false, std::get<FramePlan>(r).after); Check(orders(q) == 1 && !named(q), "between: and everybody waits for it"); } }
    // the other queue: a wait for that frame, no barrier
    const FramePlan beside = plan(first, Compute, true, {}, false, {.keep_order = false, .second_queue = true}, true);
    Check(beside.steps[0].lane == Lane::Compute, "between: on the second queue");
    { const auto p = plan(second, Vertex, false, beside.after); Check(orders(p) == 0 && p.steps[0].waits_frame == 1, "between: a read here of what the other queue wrote waits for that frame");
      Check(plan(at(3, 7, 0, 1, 1), Pixel, false, p.after).steps[0].waits_frame == 0, "between: once"); }
    // a plan that was never submitted leaves no trace: the next one is made from what the last submitted one left
    (void)plan(second, Compute, true, reads.after);
    Check(orders(plan(second, Compute, true, reads.after)) == 1, "between: after a cancelled plan the reads are still there");
    // too many to remember: one use of everything for each queue that had any, and both are waited for
    { ResourceTable t{{1, 1, 1}}, next{{1, 2, 1}};
      std::vector<PassDecl> p{{"here", {}}, {.name = "beside", .uses = {}, .beside = true}};
      for (u32 i = 1; i <= 2 * 2500 + 1; ++i) {
          const Key k{1, i, 1, Kind::Resource};
          for (ResourceTable* x : {&t, &next}) x->Set({.resource = k, .content = 1, .storage = 1, .lease = std::make_shared<Backing>(Backing{i, 0, 256, 1}), .provenance = Provenance::EngineImport});
          if (i <= 5000) p[i % 2].uses.push_back({k, i % 2 == 0 ? Vertex : Compute, false, {}});
      }
      const auto r = PlanFrame(p, t, {.keep_order = false, .second_queue = true});
      const auto& kept = ok(r) ? std::get<FramePlan>(r).after.uses : std::vector<CarriedUse>{};
      Check(kept.size() < Carried::Most && std::count_if(kept.begin(), kept.end(), [](const CarriedUse& u) { return u.everything; }) == 2, "between: of 5,000 uses the early ones become one for each queue");
      if (ok(r)) { const std::vector<PassDecl> q{{"w", {{Key{1, 5001, 1, Kind::Resource}, Compute, true, {}}}}}; const auto s = PlanFrame(q, next, {}, std::get<FramePlan>(r).after);
        Check(ok(s) && std::get<FramePlan>(s).steps[0].before.size() == 1 && std::get<FramePlan>(s).steps[0].waits_frame == 1, "between: then everybody waits for both queues"); } }
    { // one image, its stencil counted in while its depth is looked at
      Case f;
      f.Add({.name = "depth", .image = true, .depth = true, .filled = true});
      const Key depth = f.things[0].key;
      const PassUse both{.resource = depth, .stage = Stage::DepthTarget, .write = true, .keeps = true, .also = Work(Stage::Pixel, false)};
      f.passes = {{"drawn", {{depth, Stage::DepthTarget, true}}}, {"looked at and counted in", {both}}, {"written anew", {{depth, Stage::Copy, true}}}};
      const auto r = PlanFrame(f.passes, f.table);
      Check(ok(r) && Judge(f, std::get<FramePlan>(r)).empty(), "looked at while written: planned, and nothing is missing");
      if (ok(r)) {
          const FramePlan& p = std::get<FramePlan>(r);
          const auto to = [&](std::size_t s) { WorkMask m = 0; for (const PlannedBarrier& b : p.steps[s].before) m |= b.to; return m; };
          const auto from = [&](std::size_t s) { WorkMask m = 0; for (const PlannedBarrier& b : p.steps[s].before) m |= b.from; return m; };
          Check((to(1) & Work(Stage::Pixel, false)) != 0 && (to(1) & Work(Stage::DepthTarget, true)) != 0, "looked at while written: the write before it is shown to both");
          Check((from(2) & Work(Stage::Pixel, false)) != 0 && (from(2) & Work(Stage::DepthTarget, true)) != 0, "looked at while written: the write behind it waits for both");
          FramePlan blind = p;
          for (PlanStep& s : blind.steps) for (PlannedBarrier& b : s.before) b.to &= ~Work(Stage::Pixel, false);
          Check(!Judge(f, blind).empty(), "looked at while written: without the looking in the barrier it is caught");
          blind = p;
          for (PlannedBarrier& b : blind.steps[2].before) b.from &= ~Work(Stage::Pixel, false);
          Check(!Judge(f, blind).empty(), "looked at while written: a later write that does not wait for the looking is caught");
      }
      for (const PassUse& wrong : {PassUse{.resource = depth, .stage = Stage::DepthTarget, .write = true, .also = Work(Stage::Pixel, false)}, PassUse{.resource = depth, .stage = Stage::DepthTarget, .also = Work(Stage::Pixel, false)},
                                   PassUse{.resource = depth, .stage = Stage::DepthTarget, .write = true, .keeps = true, .also = Work(Stage::Compute, true)}}) {
          f.passes[1].uses = {wrong};
          Check(!ok(PlanFrame(f.passes, f.table)), "looked at while written: only by a write that keeps, and only looked at");
      } }
    // the scene colour: the frame before is where it comes from (found in the live traces and the recorded pixels; this fixture had the first lighting pass fill it until then)
    const Case now = Cave();
    const Key scene = now.things[Hdr].key;
    const auto scene_is = [&](bool filled, int writer, Code want, const char* what) {
        Case f = now;
        if (!filled) { auto s = *f.table.Find(scene); s.content = 0, s.provenance = Provenance::Unknown, f.table.Set(s); }
        if (writer >= 0) f.Pend(scene, static_cast<u32>(writer));
        const auto r = PlanFrame(f.passes, f.table);
        Check(want == Code::None ? ok(r) : !ok(r) && std::get<Refusal>(r).code == want, std::string("scene colour: ") + what + (ok(r) ? "" : ": " + std::string(std::get<Refusal>(r).code.name)));
    };
    scene_is(true, -1, Code::None, "published by the frame before");
    scene_is(false, -1, Code::MissingProducer, "nobody made it");
    scene_is(true, 0, Code::PendingWriter, "the frame before is not finished, and nobody says when");
    for (u32 p = 0; p < now.passes.size(); ++p) if (std::any_of(now.passes[p].uses.begin(), now.passes[p].uses.end(), [&](const PassUse& u) { return u.write && u.resource == scene; })) scene_is(true, static_cast<int>(p) + 1, Code::Cycle, "a pass that draws onto it cannot be where it comes from");
    { Case f = now; f.passes.insert(f.passes.begin(), {"last frame's picture", {{scene, Compute, true, {}}}}), f.Pend(scene, 1);
      const auto r = PlanFrame(f.passes, f.table);
      Check(ok(r) && Judge(f, std::get<FramePlan>(r)).empty(), "scene colour: pending, and its writer is in the plan");
      const auto& after = ok(r) ? std::get<FramePlan>(r).needs[10].after : std::vector<u32>{};
      Check(f.passes[10].name == "sky" && std::find(after.begin(), after.end(), 1u) != after.end(), "scene colour: the sky waits for that writer"); }
    { Case f = now; // (as the first lighting pass was declared before)
      const auto pass = [&](const char* name) { return std::find_if(f.passes.begin(), f.passes.end(), [&](const PassDecl& p) { return p.name == name; }); };
      for (PassUse& u : pass("deferred, first")->uses) if (u.resource == scene) u.keeps = false;
      auto s = *f.table.Find(scene); s.content = 0, f.table.Set(s); f.passes.erase(pass("sky"));
      Check(ok(PlanFrame(f.passes, f.table)), "scene colour: a pass said to fill it hides that nobody made it: the declaration has to be measured"); }
    // frame behind frame, on one queue and two
    const Case thrice = Cave(3);
    const std::size_t each = now.passes.size();
    One(thrice, {each, 2 * each}, "three frames of the cave", true);
    { std::string no; const FramePlan blind = Joined(thrice, {each, 2 * each}, {}, false, no);
      std::printf("three frames of the cave without the hand-over: %s\n", Judge(thrice, blind).c_str()); }
    // and it stays small: 500 frames of the cave
    const Case cave = Cave();
    Carried left;
    std::size_t most = 0;
    u32 barriers = 0, later = 0;
    for (u32 i = 1; i <= 500; ++i) {
        ResourceTable t = cave.table;
        t.Restamp({1, i, 1});
        const auto r = PlanFrame(cave.passes, t, {}, left);
        if (!ok(r)) { Check(false, "between: the cave again and again: " + std::get<Refusal>(r).detail); break; }
        left = std::get<FramePlan>(r).after, most = std::max(most, left.uses.size());
        if (i == 10) barriers = std::get<FramePlan>(r).barriers;
        later = std::get<FramePlan>(r).barriers;
    }
    Check(most < 200 && barriers == later, "between: what is handed on does not grow");
    std::printf("between: the cave hands on at most %zu uses, %u barriers a frame\n", most, later);
}
Code CodeOf(const Result<FramePlan>& r) { return ok(r) ? Code::None : std::get<Refusal>(r).code; }
void Refused() {
    Case f;
    const Key image = f.Add({.name = "image", .image = true, .mips = 2, .layers = 2}).key, empty = f.Add({.name = "empty", .filled = false}).key, buffer = f.Add({.name = "buffer"}).key;
    const auto plan = [&](std::vector<PassDecl> p) { return PlanFrame(p, f.table); };
    using enum Stage;
    Check(CodeOf(plan({{"a", {{empty, Compute, false, {}}}}})) == Code::MissingProducer, "a read of nothing");
    Check(ok(plan({{"a", {{empty, Compute, true, {}}}}, {"b", {{empty, Compute, false, {}}}}})), "a read of what was just written");
    Check(CodeOf(plan({{"a", {{Key{1, 99, 1, Kind::Resource}, Compute, true, {}}}}})) == Code::NoTarget, "an unknown resource");
    Check(CodeOf(plan({{"a", {{buffer, Compute, true, {0, 4 * Unit + 1}}}}})) == Code::RangeOutOfLease, "a range too long");
    Check(CodeOf(plan({{"a", {{image, ColorTarget, true, {.mip_end = 1}}, {image, Pixel, false, {}}}}})) == Code::AliasConflict, "a target also read");
    Check(ok(plan({{"a", {{image, ColorTarget, true, {.mip_end = 1}}, {image, Pixel, false, {.mip = 1}}}}})), "one mip made from another");
    Check(CodeOf(plan({{"a", {{image, Pixel, false, {.mip = 1, .mip_end = 1}}}}})) == Code::InvalidRange, "no mips");
    Check(CodeOf(plan({{"a", {{image, Pixel, false, {.mip_end = 3}}}}})) == Code::InvalidRange, "mips it does not have");
    // contents: all of what is read, not some of it (found by an independent review, 17 December 2026)
    const Key low = f.Add({.name = "low", .allocation = 5, .base = 0, .units = 4, .filled = false}).key, high = f.Add({.name = "high", .allocation = 5, .base = 2, .units = 4, .filled = false}).key;
    const Key held = f.Add({.name = "held", .allocation = 5, .base = 0, .units = 6}).key, over = f.Add({.name = "image in it", .image = true, .allocation = 5, .base = 0, .units = 2, .filled = false}).key;
    const Key blank = f.Add({.name = "blank", .image = true, .mips = 2, .layers = 2, .filled = false}).key, painted = f.Add({.name = "painted", .image = true, .allocation = 6}).key, under = f.Add({.name = "under it", .allocation = 6, .filled = false}).key;
    ResourceTable silent = f.table;
    { auto s = *silent.Find(blank); s.mips = s.layers = 0; silent.Set(s); }
    const auto wr = [](Key k, Part p = {}, bool keeps = false) { return PassDecl{"w", {{k, Compute, true, p, keeps}}}; };
    const auto rd = [](Key k, Part p = {}) { return PassDecl{"r", {{k, Compute, false, p}}}; };
    const auto bytes = [](u64 a, u64 b) { return Part{a * Unit, b * Unit}; };
    const auto box = [](u32 m, u32 n, u32 l, u32 k) { return Part{.mip = m, .mip_end = n, .layer = l, .layer_end = k}; };
    const auto refused = [&](std::vector<PassDecl> p, const char* what) { Check(CodeOf(plan(std::move(p))) == Code::MissingProducer, std::string("has to be refused: ") + what); };
    const auto taken = [&](std::vector<PassDecl> p, const char* what) { Check(ok(plan(std::move(p))), std::string("has to be taken: ") + what); };
    refused({wr(empty, bytes(0, 1)), rd(empty)}, "one unit written, four read");
    refused({wr(empty, bytes(0, 2)), wr(empty, bytes(3, 4)), rd(empty)}, "a hole in the middle");
    refused({wr(empty, {0, 2 * Unit - 1}), wr(empty, bytes(2, 4)), rd(empty)}, "one byte short");
    taken({wr(empty, bytes(0, 2)), wr(empty, bytes(2, 4)), rd(empty)}, "two halves, then all");
    taken({wr(empty, bytes(1, 4)), wr(empty, bytes(0, 2)), rd(empty)}, "halves that overlap, the other way round");
    taken({wr(empty, bytes(1, 2)), rd(empty, bytes(1, 2))}, "only what was written");
    refused({wr(blank, box(0, 1, 0, 2)), rd(blank)}, "one mip of two");
    refused({wr(blank, box(0, 2, 0, 1)), rd(blank)}, "one layer of two");
    refused({wr(blank, box(0, 1, 0, 1)), wr(blank, box(1, 2, 1, 2)), rd(blank)}, "the diagonal of mips and layers");
    refused({wr(blank, box(0, 1, 0, 1)), wr(blank, box(0, 1, 1, 2)), wr(blank, box(1, 2, 0, 1)), rd(blank)}, "three of four");
    taken({wr(blank, box(0, 1, 0, 1)), wr(blank, box(0, 1, 1, 2)), wr(blank, box(1, 2, 0, 2)), rd(blank)}, "all four in three writes");
    taken({wr(blank, box(0, 1, 0, 2)), rd(blank, box(0, 1, 1, 2))}, "a layer of the mip that was written");
    refused({{.name = "?", .unknown = true}, rd(empty)}, "an undeclared pass before it");
    refused({wr(empty, bytes(0, 2)), {.name = "?", .unknown = true}, rd(empty)}, "half, and an undeclared pass");
    taken({wr(empty), {.name = "?", .unknown = true}, rd(empty)}, "all written, then an undeclared pass");
    taken({wr(low), rd(high, bytes(0, 2))}, "through another buffer of the same memory");
    refused({wr(low), rd(high)}, "the other buffer, further than that");
    taken({wr(low), wr(high, bytes(2, 4)), rd(high)}, "half through the other buffer, half through its own");
    refused({rd(high)}, "contents published for another name of the memory only");
    taken({rd(held), wr(low), rd(held)}, "published, then partly written through another buffer");
    refused({wr(over), rd(held)}, "published, then an image drawn into that memory");
    taken({wr(over), rd(held, bytes(2, 6))}, "the part beside that image");
    taken({wr(over), wr(held, bytes(0, 2)), rd(held)}, "and written again after it");
    refused({wr(over), wr(low), rd(over)}, "an image whose memory a buffer wrote over");
    refused({wr(under), rd(painted)}, "a published image, written over");
    taken({wr(under), wr(painted), rd(painted)}, "drawn again after that");
    refused({wr(empty, {}, true), rd(empty)}, "a blend onto nothing");
    refused({wr(empty, bytes(0, 2)), wr(empty, {}, true)}, "a blend onto half of it");
    taken({wr(empty), wr(empty, {}, true), rd(empty)}, "a blend onto what was filled");
    // readiness: who still has to write it, and is that somebody the plan can wait for (the L2.5 audit, 17 December 2026)
    const auto when = [&](Key k, u32 writer, std::vector<PassDecl> p, Code want, const char* what) {
        Case c = f;
        c.Pend(k, writer);
        const Code got = CodeOf(PlanFrame(p, c.table));
        c.passes = p;
        Check(got == want && Contents(c) == (want == Code::None), std::string("readiness: ") + what + ": " + std::string(got.name));
    };
    when(held, 1, {wr(held), rd(held)}, Code::None, "its writer comes before the reader and writes all of it");
    when(empty, 1, {wr(empty), wr(empty, bytes(0, 1), true), rd(empty)}, Code::None, "and a blend onto it");
    when(held, 1, {wr(held, bytes(0, 3)), rd(held)}, Code::MissingProducer, "its writer leaves a part: what it held before is not promised any more");
    when(held, 0, {rd(held)}, Code::PendingWriter, "written outside, read here");
    when(held, 0, {wr(held), rd(held)}, Code::PendingWriter, "written outside, and here too");
    when(held, 0, {rd(low)}, Code::PendingWriter, "written outside, touched here under another name");
    when(held, 0, {wr(low)}, Code::PendingWriter, "written outside, written here under another name");
    when(over, 0, {rd(held, bytes(1, 2))}, Code::PendingWriter, "an image written outside, a buffer over its memory");
    when(over, 0, {rd(held, bytes(2, 6))}, Code::None, "the part of the buffer beside that image");
    when(held, 0, {rd(buffer)}, Code::None, "written outside, and nobody here comes near it");
    when(held, 0, {rd(buffer), {.name = "?", .unknown = true}}, Code::PendingWriter, "written outside, and one here does not say what it touches");
    when(held, 7, {rd(held)}, Code::MissingWriter, "a writer that is not in the plan");
    when(held, 1, {rd(buffer), rd(held)}, Code::MissingWriter, "a writer that does not declare the write");
    when(held, 1, {{.name = "?", .unknown = true}, rd(held)}, Code::MissingWriter, "an undeclared pass said to be the writer");
    when(held, 1, {wr(held, {}, true)}, Code::Cycle, "a pass that builds on its own result");
    when(held, 2, {wr(held), wr(held, {}, true), rd(held)}, Code::None, "a pass that builds on an earlier one, and is the last writer");
    when(held, 2, {rd(held), wr(held)}, Code::Cycle, "a writer behind its reader");
    when(held, 3, {wr(held), rd(held), wr(held)}, Code::None, "a writer behind a reader that an earlier pass served");
    when(painted, 1, {wr(painted), rd(painted)}, Code::None, "an image");
    const auto quiet = [&](std::vector<PassDecl> p) { return CodeOf(PlanFrame(p, silent)); };
    const Code some = quiet({wr(blank, box(0, 2, 0, 2)), rd(blank)}), whole = quiet({wr(blank), rd(blank)});
    Check(some == Code::MissingProducer && whole == Code::None, "an image of unknown extent: all of it only by all of it");
}
} // namespace
int main(int argc, char** argv) {
    const Case cave = Cave();
    for (const bool two : {false, true}) {
        const auto p = PlanFrame(cave.passes, cave.table, {.keep_order = false, .second_queue = two});
        std::printf("the cave's lighting, %s: ", two ? "two queues" : "one queue");
        if (ok(p)) { const auto& x = std::get<FramePlan>(p); std::printf("%u levels, %u barriers, %u waits across\n", x.levels, x.barriers, x.cuts), Print(cave, x); }
    }
    One(cave, "cave");
    Refused(), Between();
    const u32 n = argc > 1 ? static_cast<u32>(std::atoi(argv[1])) : 1000;
    for (u32 seed = 1; seed <= n; ++seed) One(Random(seed, {.both = seed % 2 == 0}), "random " + std::to_string(seed));
    for (u32 seed = 1; seed <= n; ++seed) Several(Random(seed, {.both = seed % 2 == 0}), seed);
    // (one that is not caught: what goes over the cut was ordered by chance, by a barrier for something else)
    Check(cuts.crossed > n && cuts.blind_seen * 100 >= cuts.blind * 98, "frames: plans that do not know the frames before them are caught");
    std::printf("several frames: %llu runs, %llu frames joined, up to %llu uses handed on; without the hand-over %llu of %llu caught; one barrier or wait out: seen %llu of %llu times\n", static_cast<unsigned long long>(cuts.frames), static_cast<unsigned long long>(g_seams.frames),
                static_cast<unsigned long long>(g_seams.most), static_cast<unsigned long long>(cuts.blind_seen), static_cast<unsigned long long>(cuts.blind), static_cast<unsigned long long>(cuts.needed), static_cast<unsigned long long>(cuts.dropped));
    // and frames that read anything: refused exactly when a read finds nothing
    u32 legal = 0, illegal = 0;
    for (u32 seed = 1; seed <= 4 * n; ++seed) {
        const Case f = Random(seed, {.passes = 6, .loose = true});
        const bool good = Contents(f);
        const auto p = PlanFrame(f.passes, f.table, {.keep_order = false, .second_queue = true});
        ++(good ? legal : illegal);
        Check(good ? ok(p) : CodeOf(p) == Code::MissingProducer, "contents, random " + std::to_string(seed) + (good ? ": refused though all is there" : ": a read of nothing was not refused"));
        if (ok(p)) { const std::string bad = Judge(f, std::get<FramePlan>(p)); Check(bad.empty(), "contents, random " + std::to_string(seed) + ": " + bad); }
    }
    Check(legal > n / 4 && illegal > n / 4, "both kinds are there");
    // the same with resources that are not ready: written outside, by a pass of the frame, by one that does not write it, by none that is there
    u32 taken = 0, left = 0, served = 0;
    for (u32 seed = 1; seed <= 4 * n; ++seed) {
        Case f = Random(seed + 100000, {.passes = 6, .loose = seed % 2 == 0});
        std::mt19937 rng{seed};
        for (std::size_t i = 0; i < f.things.size(); ++i) {
            const Key k = f.things[i].key;
            if (rng() % 3 != 0 || f.passes.empty()) continue;
            std::vector<u32> writers;
            for (u32 p = 0; p < f.passes.size(); ++p) if (std::any_of(f.passes[p].uses.begin(), f.passes[p].uses.end(), [&](const PassUse& u) { return u.write && u.resource == k; })) writers.push_back(p + 1);
const bool kind_ones = seed % 4 < 2; // (one writer that cannot be waited for refuses a whole frame: in half of the frames there is none)
            if (kind_ones && writers.empty()) continue;
            const u32 kind = kind_ones ? 3 : static_cast<u32>(rng() % 12);
            f.Pend(k, kind == 0 ? 0 : kind == 1 ? static_cast<u32>(f.passes.size()) + 2 : kind == 2 || writers.empty() ? 1 + static_cast<u32>(rng() % f.passes.size()) : writers[rng() % writers.size()]);
        }
        const bool good = Contents(f);
        const auto p = PlanFrame(f.passes, f.table, {.keep_order = false, .second_queue = true});
        ++(good ? taken : left);
        served += good && std::any_of(f.things.begin(), f.things.end(), [&](const Thing& t) { return t.pending && std::any_of(f.passes.begin(), f.passes.end(), [&](const PassDecl& d) { return std::any_of(d.uses.begin(), d.uses.end(), [&](const PassUse& u) { return u.resource == t.key && !u.write; }); }); });
        Check(good == ok(p), "readiness, random " + std::to_string(seed) + (good ? ": refused though it can be proven: " + (ok(p) ? std::string{} : std::get<Refusal>(p).detail) : ": taken without proof"));
        if (ok(p)) { const std::string bad = Judge(f, std::get<FramePlan>(p)); Check(bad.empty(), "readiness, random " + std::to_string(seed) + ": " + bad); }
    }
    Check(taken > n / 4 && left > n / 4 && served > n / 10, "readiness: both kinds are there, and reads of what a pass makes ready");
    std::printf("readiness: %u frames taken (%u of them read something a pass first has to make), %u refused\n", taken, served, left);
    std::printf("contents: %u frames with all reads covered, %u with one that is not\n", legal, illegal);
    std::printf("%llu plans: %llu steps, %llu levels, %llu barriers, %llu waits across, %llu steps on the second queue; one taken away %llu times, seen %llu times\n", static_cast<unsigned long long>(g.frames), static_cast<unsigned long long>(g.steps),
                static_cast<unsigned long long>(g.levels), static_cast<unsigned long long>(g.barriers), static_cast<unsigned long long>(g.waits), static_cast<unsigned long long>(g.beside), static_cast<unsigned long long>(g.dropped), static_cast<unsigned long long>(g.caught));
    // (an order too few is a fault, always. One too many costs a little: the box around two separate pieces can name more than either)
    Check((g.dropped - g.caught) * 10000 <= g.dropped + 10000, "more than one barrier in 10,000 is not needed");
    std::vector<double> us;
    for (int i = 0; i < 2000; ++i) {
        const auto t = std::chrono::steady_clock::now();
        const auto p = PlanFrame(cave.passes, cave.table, {.keep_order = false, .second_queue = true});
        us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count());
        if (!ok(p)) return 1;
    }
    std::sort(us.begin(), us.end());
    std::printf("planning the cave: %.1f us in the middle, %.1f at the 99th percentile\n", us[us.size() / 2], us[us.size() * 99 / 100]);
    std::printf("%s frame plan: %d checks, %d failed\n", g_failed == 0 ? "PASS" : "FAIL", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
