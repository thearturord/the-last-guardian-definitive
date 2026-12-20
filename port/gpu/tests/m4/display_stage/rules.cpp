// SPDX-License-Identifier: GPL-2.0-or-later
// Rule tests of the display stage (native/display_stage): the cave's interval plans as seven steps in the game's order, the barriers each step needs
// (with and without the game's overlays between Post 2 and the conversion), every deliberately broken fact refused for its reason, the command
// table binding what each program reads in the game's context slots (descriptor order is not slot order), and the interval contract across the
// frame mark with its wrong answers. CPU only. Run by tests/m4/display_stage/run.sh --rules.
#include "display_stage/commands.h"
#include "display_stage/observe.h"
#include "display_stage/target.h"
#include <algorithm>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>

using namespace display_stage;
using frame_passes::PostFacts;
using render::Stage;
using render::Work;
namespace {
unsigned checks = 0, failed = 0;
void Check(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL %s\n", what.c_str()); }

// The cave at 320x180 as recording m4ref1 has it (formats: Vulkan numbers; storage: texture numbers of that recording; the display image has no
// texture number in the recording: a stand-in)
constexpr u64 DisplayStorage = 1ull << 40 | 72;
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
DisplayFacts Cave(u64 interval) {
    DisplayFacts f;
    f.interval = interval, f.picture = interval - 1;
    auto& a = f.aa;
    a.mode = 2, a.kind = 2;
    a.source = {{320, 180, 122}, 31151, 1, interval - 1};
    a.area = {{160, 560, 16}, 31076};
    a.search = {{64, 16, 9}, 31079};
    a.edges = {{320, 180, 122}, 31084};
    a.weights = {{320, 180, 37}, 31034};
    a.target = {{320, 180, 122}, 31031};
    a.vertex = {0x0ea3ec8b, 0x0a449aef, 0x0811cca2};
    a.fragment = {0x248ce988, 0xf485cf34, 0x9337244f};
    auto& b = f.post2;
    b.interval = interval, b.picture = interval - 1;
    b.colour = {{320, 180, 122}, 31031, 1};
    b.bloom = {{160, 90, 122}, 31104, 5, interval - 1};
    b.remap0 = {{64, 64, 44, 64}, 31197};
    b.remap1 = {{64, 64, 44, 64}, 44038};
    b.target = {{320, 180, 122}, 31151};
    b.block = 34507576832, b.blockBytes = 608;
    f.overlays = {.known = true, .target = 31151};
    auto& h = f.hdr;
    h.route = h.display = true;
    h.white = 1.0f;
    h.source = {{320, 180, 122}, 31151};
    h.display_image = {{320, 180, DisplayStorageFormat}, DisplayStorage};
    h.view_format = DisplayViewFormat;
    return f;
}
bool Needs(const render::FramePlan& p, u32 later, u32 earlier) {
    const auto& n = p.needs.at(later).after;
    return std::find(n.begin(), n.end(), earlier + 1) != n.end();
}
/// a barrier in front of `step` on `key`, or on all memory (how the planner orders a write after a read), that orders `from` work before `to` work
bool Barrier(const render::FramePlan& p, u32 step, render::Key key, render::WorkMask from, render::WorkMask to) {
    return std::ranges::any_of(p.steps.at(step).before,
                               [&](const render::PlannedBarrier& b) { return (b.resource == key || !b.resource.valid()) && (b.from & from) && (b.to & to); });
}
/// such a barrier in front of any step from `first` up to `step` (the planner batches a barrier at the earliest step it can)
bool BarrierBy(const render::FramePlan& p, u32 first, u32 step, render::Key key, render::WorkMask from, render::WorkMask to) {
    for (u32 s = first; s <= step; s++) if (Barrier(p, s, key, from, to)) return true;
    return false;
}
bool AnyBarrier(const render::FramePlan& p, u32 step, render::Key key) {
    return std::ranges::any_of(p.steps.at(step).before, [&](const render::PlannedBarrier& b) { return b.resource == key; });
}
} // namespace

int main() {
    const char* why = nullptr;
    const auto pixel = Work(Stage::Pixel, false), target = Work(Stage::ColorTarget, true), compute = Work(Stage::Compute, true),
               computeRead = Work(Stage::Compute, false);
    // 1. the cave's plan
    const auto plan = PlanDisplay(Cave(1), why);
    Check(plan.has_value(), std::string("the cave's display stage plans: ") + (why ? why : "") + " " + frame_passes::post_detail::Detail());
    if (!plan) return std::printf("FAIL display stage rules: no plan\n"), 1;
    const auto& p = plan->frame;
    Check(!plan->overlays && plan->passes[StepOverlays].uses.empty(), "no overlays in the cave: the overlay step touches nothing");
    Check(plan->smaa.constants == std::array<float, 8>{0, 0, 0, 0, 1 / 320.f, 1 / 180.f, 320, 180}, "SMAA metrics: zeros, 1/w, 1/h, w, h");
    Check(plan->hdr.constants == std::array<float, 4>{1, 0, 0, 0} && plan->hdr.draw.vertex == 0x1568d230 && plan->hdr.draw.fragment == 0xd1884a19,
          "HDR: the white level and PS_ConvertHDR");
    Check(plan->post2.compute.groups == std::array<u32, 3>{20, 23, 1}, "Post 2 20x23");
    Check(Needs(p, StepWeights, StepEdges) && Needs(p, StepBlend, StepWeights) && Needs(p, StepPost2, StepBlend) && Needs(p, StepHdr, StepPost2) &&
              Needs(p, StepPresenter, StepHdr),
          "edges -> weights -> blend -> Post 2 -> conversion -> presenter");
    Check(Barrier(p, StepWeights, keys::Of(keys::Edges), target, pixel), "weights wait for the edges (attachment write -> sampled)");
    Check(Barrier(p, StepBlend, keys::Of(keys::Weights), target, pixel), "the blend waits for the weights");
    Check(Barrier(p, StepPost2, keys::S(), target, computeRead), "Post 2 waits for the blend's S");
    Check(Barrier(p, StepPost2, keys::T(), pixel, compute), "Post 2's write of T waits for the edge and blend reads of T (write after read)");
    Check(Barrier(p, StepHdr, keys::T(), compute, pixel), "the conversion waits for Post 2's T (no overlays: straight from Post 2)");
    Check(Barrier(p, StepPresenter, keys::Display(), target, pixel), "the presenter waits for the display image");
    Check(!AnyBarrier(p, StepEdges, keys::T()), "nothing before the edges in a lone plan: T is Post 1's, published");

    // 2. with the game's overlays declared: the conversion waits for them, not for Post 2
    {
        auto f = Cave(1);
        f.overlays.items = 2, f.overlays.sprites = 3, f.allowOverlays = true;
        const auto o = PlanDisplay(f, why);
        Check(o.has_value() && o->overlays, std::string("overlays declared: plans: ") + (why ? why : ""));
        if (o) {
            Check(Needs(o->frame, StepOverlays, StepPost2) && Needs(o->frame, StepHdr, StepOverlays), "Post 2 -> overlays -> conversion");
            Check(Barrier(o->frame, StepOverlays, keys::T(), compute, target), "the overlays wait for Post 2's T (they keep what is there)");
            Check(Barrier(o->frame, StepHdr, keys::T(), target, pixel), "the conversion waits for the overlays' writes of T");
            Check(!Barrier(o->frame, StepHdr, keys::T(), compute, pixel) || Barrier(o->frame, StepOverlays, keys::T(), compute, target),
                  "Post 2's write already made visible to the overlays");
        }
        // control: the same overlays declared without the write (a declaration that forgets them) lets the conversion run straight after Post 2
        auto forgot = *o;
        forgot.passes[StepOverlays].uses.pop_back();
        render::ResourceTable table({1, 1, 1});
        detail::Table(table, f, true, 0);
        const auto made = render::PlanFrame(forgot.passes, table);
        Check(render::ok(made) && !Barrier(std::get<render::FramePlan>(made), StepHdr, keys::T(), target, pixel),
              "control: overlays declared without their write give the conversion no wait for them (why the write must be declared)");
    }

    // 3. refusals, each for its reason
    unsigned refusals = 0;
    const auto refused = [&](std::function<void(DisplayFacts&)> change, const char* expected) {
        DisplayFacts f = Cave(1);
        change(f);
        const char* text = nullptr;
        const bool ok = !PlanDisplay(f, text) && text && std::string_view{text} == expected;
        Check(ok, std::string("refuses ") + expected + ", says " + (text ? text : "nothing (it planned)"));
        refusals += ok;
    };
    refused([](DisplayFacts& f) { f.interval = 3; }, "not_the_next_interval");
    refused([](DisplayFacts& f) { f.picture = NotKnown; }, "not_the_next_interval");
    refused([](DisplayFacts& f) { f.post2.interval = 2, f.post2.picture = 1; }, "not_the_next_interval");
    refused([](DisplayFacts& f) { f.aa.checkerboard = true; }, "output_route");
    refused([](DisplayFacts& f) { f.hdr.route = false; }, "output_route");
    refused([](DisplayFacts& f) { f.aa.c8 = true; }, "aa_c8_owner");
    refused([](DisplayFacts& f) { f.aa.kind = 3; }, "aa_mode");
    refused([](DisplayFacts& f) { f.aa.mode = 4; }, "aa_mode");
    refused([](DisplayFacts& f) { f.aa.edges.storage = 0; }, "storage_unknown");
    refused([](DisplayFacts& f) { f.hdr.display_image.storage = 0; }, "storage_unknown");
    refused([](DisplayFacts& f) { f.aa.source.shape.width = f.aa.target.shape.width = f.aa.edges.shape.width = f.aa.weights.shape.width = 640; }, "aa_shape");
    refused([](DisplayFacts& f) { f.aa.weights.shape.format = 122; }, "aa_shape");
    refused([](DisplayFacts& f) { f.aa.fragment[2] = 0x12345678; }, "aa_shape");
    refused([](DisplayFacts& f) { f.aa.weights.storage = f.aa.edges.storage; }, "aa_shape");
    refused([](DisplayFacts& f) { f.aa.source.storage = 31030; }, "aa_source_not_post_target");
    refused([](DisplayFacts& f) { f.aa.source.made = 1; }, "aa_source_not_the_picture");
    refused([](DisplayFacts& f) { f.aa.source.made = NotKnown; }, "aa_source_not_the_picture");
    refused([](DisplayFacts& f) { f.aa.target.storage = 31033; }, "aa_target_not_post_colour");
    refused([](DisplayFacts& f) { f.post2.bloom.made = 1; }, "bloom_not_of_the_picture");
    refused([](DisplayFacts& f) { f.post2.bloom.levels = 4; }, "shape_without_a_rule");
    refused([](DisplayFacts& f) { f.overlays.known = false; }, "overlays_unknown");
    refused([](DisplayFacts& f) { f.overlays.sprites = 1; }, "overlays_present");
    refused([](DisplayFacts& f) { f.overlays.items = 1, f.allowOverlays = true, f.overlays.target = 31033; }, "overlay_target_not_t");
    refused([](DisplayFacts& f) { f.hdr.upscaling = true; }, "hdr_upscaling");
    refused([](DisplayFacts& f) { f.hdr.display = false; }, "hdr_not_display");
    refused([](DisplayFacts& f) { f.hdr.source.storage = 31031; }, "hdr_source_not_t");
    refused([](DisplayFacts& f) { f.hdr.display_image.shape.format = DisplayViewFormat; }, "display_format");
    refused([](DisplayFacts& f) { f.hdr.view_format = DisplayStorageFormat; }, "display_format");
    refused([](DisplayFacts& f) { f.hdr.display_image.storage = 31104; }, "display_is_an_input");
    refused([](DisplayFacts& f) { f.hdr.white = 0; }, "hdr_shape");
    refused([](DisplayFacts& f) { f.hdr.white = 1.0f / 0.0f; }, "hdr_shape");
    refused([](DisplayFacts& f) { f.hdr.display_image.shape.width = 1920; }, "hdr_shape");

    // 4. the command table: programs, slots, descriptor order
    const auto t = CommandsFor(*plan, Cave(1), why);
    Check(t.has_value(), std::string("the command table: ") + (why ? why : ""));
    if (t) {
        const auto& s = t->steps;
        const auto facts = Cave(1);
        TargetObservation first{5,17}, other{5,21};
        {
            Scope a(first);
            Check(!observing->Selected(),"no pipeline observed");
            {
                Scope b(other);
                observing->Draw(5,17,64);
                Check(!observing->Selected(),"wrong target");
            }
            observing->Draw(5,17,64);
            Check(first.Selected()==64,"actual attachment after nested scope");
            observing->Draw(5,17,64);
            Check(!first.Selected(),"duplicate draws fail closed");
        }
        Check(!observing,"observer stops after draw");
        TargetObservation wrongCtx{5,17};
        wrongCtx.Draw(6,17,64);
        Check(!wrongCtx.Selected(),"wrong context");
        for (u32 offset : {0x690,0x618,0x630,0x648,0x5d0,0x5e8,0x3d0,0x600,0x678}) {
            const auto one=[&](u32 field) -> u32 {return field==offset;};
            Check(!OverlayCounts(one,true).Empty(),"live overlay list detected");
            Check(OverlayCounts(one,false).Empty()==(offset==0x3d0),"conditional overlay list");
        }
        Check(OverlayCounts([](u32 off) -> u32 {return off==0x61c || off==0x634 || off==0x3d4;},true).Empty(),
              "adjacent words do not extend counts");
        const ObservedDraw blend{0x0811cca2,0x9337244f,4,31031,{31151,31034},true,true,true};
        Check(!CompareDraw(s[StepBlend], facts, blend),"observed blend");
        const auto bad = [&](const char* reason, auto damage) {
            auto d = blend;
            damage(d);
            const auto* error = CompareDraw(s[StepBlend], facts, d);
            Check(error && std::string_view(error)==reason, std::string("observed blend refuses ")+reason);
        };
        bad("target", [](auto& d){d.target=31151;});
        bad("slot", [](auto& d){std::swap(d.slots[0],d.slots[1]);});
        bad("sampler", [](auto& d){d.samplers=1;});
        bad("viewport", [](auto& d){d.viewport=false;});
        bad("constants", [](auto& d){d.block=false;});
        bad("state", [](auto& d){d.state=false;});
        bad("program", [](auto& d){++d.ps;});
        const ObservedDraw hdr{0x1568d230,0xd1884a19,1,DisplayStorage,{31151},true,true,true};
        Check(!CompareDraw(s[StepHdr], facts, hdr),"observed HDR");
        Check(CompareDraw(s[StepPost2], facts, hdr)!=nullptr,"dispatch cannot be an observed draw");
        Check(s[StepEdges].vs == 0x0ea3ec8b && s[StepWeights].ps == 0xf485cf34 && s[StepBlend].ps == 0x9337244f && s[StepHdr].ps == 0xd1884a19 &&
                  s[StepPost2].ps == 0xcc9d059f,
              "programs");
        Check(s[StepBlend].slots[0] == Role::T && s[StepBlend].slots[1] == Role::Weights && s[StepBlend].descriptor_slot[0] == 1 && s[StepBlend].descriptor_slot[1] == 0,
              "the blend: T in slot 0, the weights in slot 1, descriptor 0 reads slot 1");
        Check(s[StepWeights].descriptor_slot == std::array<u32, 3>{0, 1, 2} && s[StepEdges].write_mask == 3 && s[StepEdges].cleared && s[StepWeights].cleared,
              "the weights read in slot order; the edges define R and G; both cleared first");
        Check(s[StepHdr].slots[0] == Role::T && s[StepHdr].target_format == 58 && s[StepHdr].view_format == 64, "the conversion: T into 58 through 64");
        for (auto i : {StepEdges, StepWeights, StepBlend}) {
            Check(s[i].blend.field == 0xe0 && s[i].blend.base == StateBase::Smaa && !s[i].raster.field,
                  "SMAA sets blend and inherits raster state");
            Check(i == StepBlend ? s[i].depth_stencil.field == 0xe8 && s[i].depth_stencil.base == StateBase::Smaa
                                 : !s[i].depth_stencil.field, "only the neighbourhood blend sets depth state");
        }
        Check(s[StepHdr].raster.field == 0x3bf8 && s[StepHdr].raster.base == StateBase::Device &&
              s[StepHdr].depth_stencil.field == 0x3c20 && s[StepHdr].depth_stencil.base == StateBase::GlobalDevice,
              "HDR raster and depth-stencil come from distinct device references");
        Check(s[StepEdges].samplers == 1 && s[StepWeights].samplers == 4 && s[StepBlend].samplers == 4 && s[StepHdr].samplers == 1,
              "pixel samplers read slots 0, 2, 2, 0");
        Check(s[StepEdges].vs_block == Block::SmaaMetrics && s[StepEdges].ps_block == Block::None, "edges read metrics only in the vertex shader");
        Check(t->post2.command.srvs[0] == Core::PostOwn::Role::Colour && t->post2.command.srvs[3] == Core::PostOwn::Role::Bloom &&
                  t->post2.command.uav == Core::PostOwn::Role::Target && OfPost(t->post2.command.uav) == Role::T,
              "Post 2: S in t0, the bloom in t3, T in u0");
        Check(s[StepOverlays].kind == Kind::GameDraws && s[StepPresenter].kind == Kind::Handoff, "overlays the game's, the presenter the port's");
        const auto wrong = CommandsFor(*plan, Cave(1), why, Fault::SlotOrder);
        Check(wrong && wrong->steps[StepBlend].descriptor_slot[0] == 0, "control: the slot-order fault binds T where the weights belong");
        const auto e = CommandsFor(*plan, Cave(1), why, Fault::HdrReadsS);
        Check(e && e->steps[StepHdr].slots[0] == Role::S, "control: the conversion fault samples S");
    }

    // 5. two intervals in a row: the contract across the frame mark
    const auto one = PlanDisplayInterval(Cave(1), CaveAsync(1), why);
    Check(one.has_value(), std::string("interval 1 plans: ") + (why ? why : "") + " " + frame_passes::post_detail::Detail());
    if (one) {
        const auto& q = one->frame;
        Check(Needs(q, IntervalPost1, StepHdr) && Needs(q, IntervalPost1, StepPost2), "Post 1 of the next picture writes T after the conversion read it and after Post 2 wrote it");
        Check(Needs(q, IntervalBloomChain, StepPost2), "the next bloom chain writes the bloom after Post 2 read it");
        Check(Barrier(q, IntervalPost1, keys::T(), pixel, compute), "Post 1 waits (write after read) for the conversion's read of T");
        const auto two = PlanDisplayInterval(Cave(2), CaveAsync(2), why, q.after);
        Check(two.has_value(), std::string("interval 2 plans on interval 1's carry: ") + (why ? why : "") + " " + frame_passes::post_detail::Detail());
        if (two) {
            const auto retirement = [&](render::Carried keep) {
                const auto pending = [&] {
                    return std::ranges::any_of(keep.uses, [](const auto& u) {
                        return !u.write && u.resource == keys::Display() && u.lane == render::Lane::Graphics;
                    });
                };
                keep.Finished(render::Lane::Graphics, 1);
                Check(pending(), "completing interval 1 must retain the presenter's interval 2 read");
                keep.Finished(render::Lane::Graphics, 2);
                Check(!pending(), "completing interval 2 retires its presenter read");
            };
            retirement(two->frame.after);
            auto display = PlanDisplay(Cave(2), why, q.after);
            Check(display.has_value(), "display-only plan on the same carry");
            if (display) retirement(display->frame.after);
            Check(Barrier(two->frame, StepEdges, keys::T(), compute, pixel), "interval 2's edges wait for interval 1's Post 1 (carried)");
            Check(BarrierBy(two->frame, StepEdges, StepHdr, keys::Display(), pixel, target), "interval 2's conversion waits for the presenter's carried read (write after read)");
            Check(Barrier(two->frame, StepHdr, keys::Display(), target, target), "interval 2's conversion after interval 1's conversion (write after write)");
            Check(Barrier(two->frame, StepPost2, keys::T(), pixel, compute), "interval 2's Post 2 after its AA read");
        }
        const auto lone = PlanDisplayInterval(Cave(2), CaveAsync(2), why);
        Check(lone && !Barrier(lone->frame, StepEdges, keys::T(), compute, pixel), "control: without the carry the edges have no wait for Post 1");
    }
    // the wrong answers about what survives the frame mark
    const auto wrongCarry = [&](DisplayCarry c, const char* what) {
        const char* text = nullptr;
        const bool ok = !PlanDisplayInterval(Cave(1), CaveAsync(1), text, {}, c) && text && std::string_view{text} == "frame_plan_refused";
        Check(ok, std::string("refuses ") + what + ": " + (text ? text : "it planned") + " " + frame_passes::post_detail::Detail());
    };
    wrongCarry({.target = false}, "T made fresh in the interval (AA reads before Post 2 writes)");
    wrongCarry({.bloom = false}, "the bloom made fresh in the interval (Post 2 reads before the chain writes)");
    {
        const char* text = nullptr;
        auto a = CaveAsync(1);
        a.target.storage = 31030;
        Check(!PlanDisplayInterval(Cave(1), a, text) && text && std::string_view{text} == "post_targets_differ", "refuses an async half writing another T");
        a = CaveAsync(2);
        Check(!PlanDisplayInterval(Cave(1), a, text) && text && std::string_view{text} == "halves_of_two_intervals", "refuses halves of two intervals");
    }
    std::printf("%s display stage rules: %u checks (%u refusals for their reason), %u failed\n", failed ? "FAIL" : "PASS", checks, refusals, failed);
    return failed ? 1 : 0;
}
