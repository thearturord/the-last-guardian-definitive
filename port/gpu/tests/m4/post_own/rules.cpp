// SPDX-License-Identifier: GPL-2.0-or-later
// Rule tests of the post stage (native/post_live): the cave's shapes plan, every deliberately broken version is refused for its reason, the stage
// table binds what the programs read, and the interval declaration orders what has to wait and refuses what would not survive the frame mark.
// CPU only. Run by tests/m4/post_own/run.sh --rules.
#include "post_live/stage.h"
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>

using namespace frame_passes;
namespace PO = Core::PostOwn;
namespace {
unsigned checks = 0, failed = 0;
void Check(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL %s\n", what.c_str()); }

// The cave at 320x180 as recording m4ref1 has it (formats: Vulkan numbers; storage: texture numbers of that recording)
PostFacts CaveAsync(u64 interval) {
    PostFacts f;
    f.interval = interval;
    f.lit = {{320, 180, 122}, 31027, 1, interval};
    f.depth = {{320, 180, 130}, interval % 2 ? 31007u : 31011u, 1, interval};
    f.otherDepth = interval % 2 ? 31011 : 31007;
    f.motion = {{320, 180, 83}, interval % 2 ? 31176u : 31180u};
    f.fog = {{160, 90, 122}, 31071};
    f.dofY = {{320, 180, 122}, 31155};
    f.dofX = {{320, 180, 122}, 31159};
    f.target = {{320, 180, 122}, 31151};
    f.block = 34511032000, f.blockBytes = 608;
    return f;
}
FinishFacts CaveFinish(u64 interval) {
    FinishFacts f;
    f.interval = interval, f.picture = interval - 1;
    f.colour = {{320, 180, 122}, 31031, 1, interval};
    f.bloom = {{160, 90, 122}, 31104, 5, interval - 1};
    f.remap0 = {{64, 64, 44, 64}, 31197};
    f.remap1 = {{64, 64, 44, 64}, 44038};
    f.target = {{320, 180, 122}, 31151};
    f.block = 34507576832, f.blockBytes = 608;
    return f;
}
bool After(const render::FramePlan& p, u32 later, u32 earlier) {
    const auto& n = p.needs.at(later).after;
    return std::find(n.begin(), n.end(), earlier + 1) != n.end();
}
/// a barrier at a step after `reader` up to `writer` that orders `from` work before `to` work, on the resource or on all memory
bool Orders(const render::FramePlan& p, u32 reader, u32 writer, render::WorkMask from, render::WorkMask to, post_detail::Role r) {
    for (u32 s = reader + 1; s <= writer; s++)
        for (const auto& b : p.steps.at(s).before)
            if ((b.resource == post_detail::KeyOf(r) || !b.resource.valid()) && (b.from & from) && (b.to & to)) return true;
    return false;
}
bool BarrierOn(const render::PlanStep& s, post_detail::Role r) {
    return std::ranges::any_of(s.before, [&](const render::PlannedBarrier& b) { return b.resource == post_detail::KeyOf(r); });
}
} // namespace

int main() {
    const char* why = nullptr;
    // 1. the cave's shapes
    const auto a = PlanPostAsync(CaveAsync(1), why);
    Check(a.has_value(), std::string("the cave's async half plans: ") + (why ? why : ""));
    if (a) {
        for (u32 i = 0; i < 3; i++) Check(a->compute[i].groups == std::array<u32, 3>{40, 23, 1}, "async groups 40x23");
        Check(a->compute[0].writeImages == 4 && a->compute[1].writeImages == 4 && a->compute[2].writeImages == 1, "async writes");
        Check(After(a->frame, 1, 0) && After(a->frame, 2, 1), "x after y, Post 1 after x");
        Check(a->frame.barriers >= 2, "barriers between the three");
        Check(BarrierOn(a->frame.steps[1], post_detail::YScratch) && BarrierOn(a->frame.steps[2], post_detail::XScratch), "the barriers are on y's and x's targets");
    }
    const auto b = PlanPostFinish(CaveFinish(1), why);
    Check(b.has_value(), std::string("the cave's Post 2 plans: ") + (why ? why : ""));
    if (b) Check(b->compute.groups == std::array<u32, 3>{20, 23, 1} && b->compute.writeImages == 1 && b->compute.samplers == 1, "Post 2 groups 20x23");

    // 2. refusals, each for its reason
    const auto refusedA = [&](std::function<void(PostFacts&)> change, const char* expected) {
        PostFacts f = CaveAsync(1);
        change(f);
        const char* text = nullptr;
        const bool ok = !PlanPostAsync(f, text) && text && std::string_view{text} == expected;
        Check(ok, std::string("async refuses ") + expected + ", says " + (text ? text : "nothing"));
    };
    refusedA([](PostFacts& f) { f.blockBytes = 640; }, "block_size");
    refusedA([](PostFacts& f) { f.fog.storage = 0; }, "storage_unknown");
    refusedA([](PostFacts& f) { f.block = 0; }, "storage_unknown");
    refusedA([](PostFacts& f) { f.lit.shape.width = 640; }, "shape_without_a_rule");
    refusedA([](PostFacts& f) { f.motion.shape.format = 122; }, "shape_without_a_rule");
    refusedA([](PostFacts& f) { f.fog.shape = {320, 180, 122}; }, "shape_without_a_rule");
    refusedA([](PostFacts& f) { f.dofX.levels = 5; }, "shape_without_a_rule");
    refusedA([](PostFacts& f) { f.lit.made = 0; }, "lit_not_this_interval");
    refusedA([](PostFacts& f) { f.lit.made = NotKnown; }, "lit_not_this_interval");
    refusedA([](PostFacts& f) { f.depth.made = 0; }, "depth_not_this_interval");
    refusedA([](PostFacts& f) { f.dofX.storage = f.dofY.storage; }, "targets_share_storage");
    refusedA([](PostFacts& f) { f.target.storage = f.dofX.storage; }, "targets_share_storage");
    refusedA([](PostFacts& f) { f.target.storage = f.lit.storage; }, "target_is_an_input");
    refusedA([](PostFacts& f) { f.dofY.storage = f.fog.storage; f.dofY.shape = f.lit.shape; }, "target_is_an_input");
    const auto refusedB = [&](std::function<void(FinishFacts&)> change, const char* expected) {
        FinishFacts f = CaveFinish(1);
        change(f);
        const char* text = nullptr;
        const bool ok = !PlanPostFinish(f, text) && text && std::string_view{text} == expected;
        Check(ok, std::string("Post 2 refuses ") + expected + ", says " + (text ? text : "nothing"));
    };
    refusedB([](FinishFacts& f) { f.blockBytes = 16; }, "block_size");
    refusedB([](FinishFacts& f) { f.remap1.storage = 0; }, "storage_unknown");
    refusedB([](FinishFacts& f) { f.bloom.levels = 4; }, "shape_without_a_rule");
    refusedB([](FinishFacts& f) { f.remap0.shape.depth = 32; }, "shape_without_a_rule");
    refusedB([](FinishFacts& f) { f.colour.shape.height = 90; }, "shape_without_a_rule");
    refusedB([](FinishFacts& f) { f.picture = f.interval; f.bloom.made = f.interval; }, "not_the_next_interval");
    refusedB([](FinishFacts& f) { f.colour.made = f.picture; }, "colour_not_this_interval");
    refusedB([](FinishFacts& f) { f.bloom.made = f.interval; }, "bloom_not_of_the_picture");     // this interval's chain: it runs after Post 2
    refusedB([](FinishFacts& f) { f.bloom.made = f.picture - 1; }, "bloom_not_of_the_picture"); // two intervals old
    refusedB([](FinishFacts& f) { f.bloom.made = NotKnown; }, "bloom_not_of_the_picture");       // no evidence (a burst's first interval)
    refusedB([](FinishFacts& f) { f.target.storage = f.colour.storage; }, "target_is_an_input");
    {   // (the first interval of a recording: no picture before it; NotKnown must never pass for a version)
        FinishFacts f = CaveFinish(1);
        f.interval = 0, f.picture = NotKnown, f.colour.made = 0, f.bloom.made = NotKnown;
        const char* text = nullptr;
        Check(!PlanPostFinish(f, text) && text && std::string_view{text} == "not_the_next_interval", "an interval with no picture before it");
        PostFacts g = CaveAsync(1);
        g.interval = NotKnown, g.lit.made = g.depth.made = NotKnown;
        Check(!PlanPostAsync(g, text) && text && std::string_view{text} == "lit_not_this_interval", "an unknown interval");
    }

    // 3. the stage tables
    const auto sa = PO::AsyncStageFor(CaveAsync(2), why);
    const auto sb = PO::FinishStageFor(CaveFinish(2), why);
    Check(sa && sb, "stage tables");
    if (sa && sb) {
        const auto fa = CaveAsync(2);
        const auto fb = CaveFinish(2);
        const auto bound = [&](const PO::Command& c) {
            bool ok = PO::StorageOf(&fa, &fb, c.uav) != 0;
            for (u32 s = 0; s < 8; s++) ok &= PO::Reads(c.program, s) == (c.srvs[s] != PO::Role::None) && (c.srvs[s] == PO::Role::None || PO::StorageOf(&fa, &fb, c.srvs[s]) != 0);
            return ok;
        };
        for (const auto& c : sa->commands) Check(bound(c) && c.context == PO::Context::Async, std::string("table binds every slot ") + PO::Names[c.step] + " reads");
        Check(bound(sb->command) && sb->command.context == PO::Context::Graphics, "table binds every slot Post 2 reads");
        Check(sa->commands[2].samplers == (PO::Sampler::PointClamp | PO::Sampler::LinearClamp) && sb->command.samplers == PO::Sampler::LinearClamp, "samplers by reflection");
        Check(PO::StorageOf(&fa, nullptr, PO::Role::Target) == PO::StorageOf(nullptr, &fb, PO::Role::Target), "Post 1 and Post 2 write one texture");
        const auto f1 = PO::AsyncStageFor(fa, why, PO::Fault::ShortPost1), f2 = PO::AsyncStageFor(fa, why, PO::Fault::SkipDofY), f4 = PO::AsyncStageFor(fa, why, PO::Fault::OtherDepth);
        const auto f8 = PO::FinishStageFor(fb, why, PO::Fault::ShortPost2);
        Check(f1 && f1->commands[2].groups[1] == 11 && f2 && f2->commands[1].srvs[0] == PO::Role::Lit && f4 && f4->commands[0].srvs[1] == PO::Role::OtherDepth &&
                  PO::StorageOf(&fa, nullptr, PO::Role::OtherDepth) != fa.depth.storage && f8 && f8->command.groups[1] == 11, "faults change what they say");
        auto noOther = fa;
        noOther.otherDepth = 0;
        Check(!PO::AsyncStageFor(noOther, why, PO::Fault::OtherDepth), "the depth fault needs the pair");
        for (u32 p : PO::Programs) for (u32 i = 0; i < (p == PO::Programs[0] || p == PO::Programs[1] ? 3u : 5u); i++) Check(PO::SlotOf(p, i) != ~0u, "slot map");
    }

    // 4. one interval with the game's neighbours: what waits for what
    const auto interval = PlanPostInterval(CaveAsync(2), CaveFinish(2), why);
    Check(interval.has_value(), std::string("interval plans: ") + (why ? why : "") + " " + post_detail::Detail());
    if (interval) {
        const auto& p = interval->frame;
        Check(After(p, IntervalPost2, IntervalAa), "Post 2 waits for AA (AA reads T, Post 2 writes it; Post 2 reads AA's colour)");
        Check(After(p, IntervalLateDraws, IntervalPost2) && After(p, IntervalDisplay, IntervalLateDraws), "late draws after Post 2, display after them");
        Check(After(p, IntervalBloom, IntervalPost2), "the bloom chain waits for Post 2's read of the picture's bloom");
        Check(After(p, IntervalPost1, IntervalDisplay), "Post 1 waits for the display conversion's read of T");
        Check(After(p, IntervalDofX, IntervalDofY) && After(p, IntervalPost1, IntervalDofX), "the chain");
        // (a read before a write needs an order only: the planner gives it as a barrier for all memory, batched by level)
        using render::Stage, render::Work;
        Check(Orders(p, IntervalPost2, IntervalBloom, Work(Stage::Compute, false), Work(Stage::Compute, true), post_detail::Bloom),
              "the bloom chain's writes wait for Post 2's reads of the picture's bloom (write after read)");
        Check(Orders(p, IntervalDisplay, IntervalPost1, Work(Stage::Pixel, false), Work(Stage::Compute, true), post_detail::Target),
              "Post 1's write of T waits for the display conversion's read (write after read)");
        Check(Orders(p, IntervalAa, IntervalPost2, Work(Stage::Pixel, false), Work(Stage::Compute, true), post_detail::Target),
              "Post 2's write of T waits for AA's read (write after read)");
        Check(Orders(p, IntervalLateDraws, IntervalDisplay, Work(Stage::ColorTarget, true), Work(Stage::Pixel, false), post_detail::Target) &&
                  Orders(p, IntervalPost2, IntervalLateDraws, Work(Stage::Compute, true), Work(Stage::ColorTarget, false) | Work(Stage::ColorTarget, true), post_detail::Target),
              "T's writes reach the late draws and the display conversion (read after write)");
        // the frame mark: what Post 1 leaves is what the next interval's AA reads
        const auto next = PlanPostInterval(CaveAsync(3), CaveFinish(3), why, p.after);
        Check(next.has_value(), std::string("next interval plans with the carried uses: ") + (why ? why : ""));
        if (next) Check(BarrierOn(next->frame.steps[IntervalAa], post_detail::Target), "AA of the next interval waits for Post 1's write of T");
        const auto fresh = PlanPostInterval(CaveAsync(3), CaveFinish(3), why);
        if (fresh) Check(!BarrierOn(fresh->frame.steps[IntervalAa], post_detail::Target), "(without the carried uses there is no wait: the control is the carry)");
        // negative controls: what does not survive the frame mark leaves a read with nothing to read
        const auto refusedI = [&](PostCarry carry, post_detail::Role on, const char* what) {
            const char* text = nullptr;
            const bool ok = !PlanPostInterval(CaveAsync(2), CaveFinish(2), text, {}, carry) && text && std::string_view{text} == "frame_plan_refused" &&
                            post_detail::Detail().find("on resource " + std::to_string(static_cast<u32>(on)) + ":") != std::string::npos;
            Check(ok, std::string("interval refuses ") + what + ", says " + (text ? text : "nothing") + " " + post_detail::Detail());
            std::printf("  refused as it should: %s (%s)\n", what, post_detail::Detail().c_str());
        };
        refusedI({.target = false}, post_detail::Target, "T made fresh by Post 2 (AA reads it first)");
        refusedI({.bloom = false}, post_detail::Bloom, "the bloom made fresh by this interval's chain (Post 2 reads it first)");
        refusedI({.bloomMips = 0}, post_detail::Bloom, "missing bloom mip zero");
        Check(PlanPostInterval(CaveAsync(2), CaveFinish(2), why, {}, {.bloomMips = 1}).has_value(),
              "Post 2 only needs mip zero published");
        Check(b && b->pass.uses.at(2).part.mip_end == 1 &&
              interval->passes[IntervalPost2].uses.at(2).part.mip_end == 1, "both declarations read only mip zero");
        auto wrong = CaveFinish(2);
        wrong.target.storage = 40000;
        const char* text = nullptr;
        Check(!PlanPostInterval(CaveAsync(2), wrong, text) && text && std::string_view{text} == "post_targets_differ", "Post 1 and Post 2 must write one texture");
        Check(!PlanPostInterval(CaveAsync(2), CaveFinish(3), text) && text && std::string_view{text} == "halves_of_two_intervals", "halves of two intervals");
    }
    std::printf("%s post stage rules: %u checks, %u failed\n", failed ? "FAIL" : "PASS", checks, failed);
    return failed ? 1 : 0;
}
