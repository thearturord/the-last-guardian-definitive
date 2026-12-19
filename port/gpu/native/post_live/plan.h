// SPDX-License-Identifier: GPL-2.0-or-later
// Depth of field and the two post programs of the cave as stages of our own frame planner. Header only: nothing of the library includes it yet
// (no live path; see native plan/opus-m4-post.md for what an integration still needs).
//
// What the game runs, in the order the port receives it (recording m4ref1, six intervals; finding post-chain-spans-two-intervals-20261219):
//   interval f+1, graphics context:  AA (S24) reads T, writes S | Post 2 cc9d059f reads S and the bloom of picture f, writes T |
//                                    the late draws S26..S28 draw over T | the display conversion reads T
//   interval f+1, async context:     ... exposure, bright pass, bloom (writes the bloom texture again) |
//                                    depth of field y 0cb316f0, x 0d3c17fd | Post 1 1ebf41f2 writes T (picture f+1)
// So one texture T holds two pictures in turn: Post 1's output (read by the next interval's AA) and Post 2's (read by the display conversion of the
// same interval). The bloom of picture f is read by Post 2 in the next interval, before that interval's bloom chain writes the texture again.
//
// Slots by the game's reflection (KB gpu_shader_resources): depth of field (layout 6003a8f492d0da3e) t0 MainTarget, t1 DepthTarget, u0, cb7 (608);
// Post 1 (c4c2512bb59d3314) t0 MainTarget (depth of field x's output), t1 DepthTarget, t4 BlurInfo (R16G16), t5 LightVolume (the fog's 160x90
// picture), u0, cb7, samplers s0 point clamp and s2 linear clamp; Post 2 (b86707f56c029cc6) t0 MainTarget (the AA output), t3 BloomTarget (five
// levels), t6 ColorRemap0, t7 ColorRemap1 (64^3), u0, cb7, sampler s2.
//
// PlanPostAsync / PlanPostFinish decide from one interval's facts whether a half may be recorded by us and give its passes for the frame planner.
// PlanPostInterval declares one whole interval with the game's neighbours as stand-ins: it is the lifetime contract (what has to survive the frame
// mark, and what has to wait for what). Queue, constant blocks, shaders, samplers and the submit stay the game's.
#pragma once
#include <algorithm>
#include <map>
#include <string>
#include <vector>
#include "frame_passes/declare.h"

namespace frame_passes {
inline constexpr u64 NotKnown = ~0ull;
/// One image of the stage: its first level's shape, its storage (0: nobody can name it), its levels and, where a decision depends on it, the
/// interval whose work left the contents read here (NotKnown: no evidence)
struct PostPicture {
    Image shape;
    u64 storage{};
    u32 levels{1};
    u64 made{NotKnown};
};
/// Depth of field and Post 1 of the picture lit in `interval` (the game's async compute context)
struct PostFacts {
    u64 interval{};
    PostPicture lit;        ///< depth of field y t0: the colour lit in this interval (after S21)
    PostPicture depth;      ///< t1 of all three: this interval's depth (one texture of a pair that changes places every interval)
    PostPicture motion;     ///< Post 1 t4 BlurInfo
    PostPicture fog;        ///< Post 1 t5 LightVolume: the fog's second picture (8d146043)
    PostPicture dofY, dofX; ///< u0 of depth of field y and x
    PostPicture target;     ///< u0 of Post 1: T, read by the next interval's AA
    u64 block{}, blockBytes{}; ///< cb7 ConstantBufferPostProcess: one range for all three
    u64 otherDepth{};       ///< the pair's other depth texture (only for a deliberate fault of the stage table; 0: not known)
};
/// Post 2 finishing picture `picture` during interval `interval` (the game's graphics context)
struct FinishFacts {
    u64 interval{}, picture{};
    PostPicture colour;         ///< t0: the AA output of this interval
    PostPicture bloom;          ///< t3: five levels; mips 0..3 the bloom chain's of `picture`; nobody writes the fifth in the recordings
    PostPicture remap0, remap1; ///< t6, t7: 64x64x64 lookup tables
    PostPicture target;         ///< u0: T, the texture Post 1 writes
    u64 block{}, blockBytes{};  ///< cb7: the graphics context's own range
};
struct PostAsyncPlan {
    std::array<render::PassDecl, 3> passes; ///< depth of field y, x, Post 1
    std::array<Work, 3> compute;
    render::FramePlan frame;
};
struct PostFinishPlan {
    render::PassDecl pass;
    Work compute;
    render::FramePlan frame;
};
/// What PlanPostInterval is told about the frame mark (the deliberate wrong answers are its negative controls)
struct PostCarry {
    bool target{true};  ///< T keeps Post 1's picture over the frame mark (else: a resource made fresh by Post 2 of this interval)
    bool bloom{true};   ///< the bloom texture keeps picture f's bloom over the frame mark (else: made fresh by this interval's bloom chain)
    u32 bloomMips{5};   ///< levels of the bloom texture whose contents are published before the interval (the chain writes 0..3)
};

namespace post_detail {
using render::Key;
/// Keys by role: the same role is the same key in every interval, so what one plan leaves (Carried) meets the next one's uses. Storage is the
/// allocation: a role given other storage (the depth pair) is not the same memory any more.
enum Role : u32 { Lit = 1, Depth, Motion, Fog, YScratch, XScratch, Target, Colour, Bloom, Remap0, Remap1, AsyncBlock, GraphicsBlock, Display, Count };
inline Key KeyOf(Role r) { return Key{1, static_cast<u32>(r), 1, render::Kind::Resource}; }
inline void Declare(render::ResourceTable& t, Role r, u64 storage, const PostPicture* p, u32 writer, render::Owner owner, u32 mips = 0) {
    using namespace render;
    const u64 bytes = p ? u64{p->shape.width} * p->shape.height * p->shape.depth * 8 * 2 : 4096;
    t.Set({KeyOf(r), 1, 1, std::make_shared<Backing>(Backing{storage, 0, bytes, 1}), writer ? Readiness::Pending : Readiness::Ready, writer, p != nullptr,
           Provenance::EngineImport, owner, p ? p->shape.width : 0u, p ? p->shape.height : 0u, p ? p->shape.format : 0u, p ? (mips ? mips : p->levels) : 0u,
           p ? 1u : 0u});
}
inline PostView ViewOf(const PostPicture& p) { return {p.shape, p.storage, 0, p.levels}; }
inline render::PassUse Read(Role r, render::Stage s = render::Stage::Compute) { return {KeyOf(r), s}; }
inline render::PassUse Whole(Role r, render::Stage s = render::Stage::Compute) { return {KeyOf(r), s, true}; }
/// (the groups cover the target: x by y texels a group)
inline bool Covers(const Work& w, const Image& i, u32 x, u32 y) { return w.groups[0] * x >= i.width && w.groups[1] * y >= i.height && w.groups[2] == 1; }
// (storage numbers of what has no backend object here: the stand-ins' targets)
inline constexpr u64 Own = ~0ull - 64;
/// The frame planner's words for the last frame_plan_refused of this thread (diagnostics only)
inline std::string& Detail() { thread_local std::string d; return d; }
inline std::string Said(const render::Refusal& r) { return std::string(r.code.name) + " on resource " + std::to_string(r.subject.index) + ": " + r.detail; }
} // namespace post_detail

/// The async half for one interval, or why not (a static text). Refused: a block size or shape the census did not see (the four rules of
/// frame_passes/post.h), a rule that writes another binding than declared, groups that miss texels, inputs of another interval than this one (the
/// lit colour, the depth), storage nobody can name, targets that share storage, a target that is an input, and whatever the frame planner refuses.
/// Whole writes: all three targets (the replay starts each from zeros and gets the game's bytes).
inline std::optional<PostAsyncPlan> PlanPostAsync(const PostFacts& f, const char*& why) {
    using namespace render;
    using namespace post_detail;
    const auto refuse = [&](const char* text) -> std::optional<PostAsyncPlan> { why = text; return {}; };
    if (f.blockBytes != 608) return refuse("block_size");
    const std::array<u64, 1> bytes{608};
    const std::array<PostView, 3> y{ViewOf(f.lit), ViewOf(f.depth), ViewOf(f.dofY)}, x{ViewOf(f.dofY), ViewOf(f.depth), ViewOf(f.dofX)};
    const std::array<PostView, 5> p1{ViewOf(f.target), ViewOf(f.dofX), ViewOf(f.motion), ViewOf(f.depth), ViewOf(f.fog)};
    for (const auto* p : {&f.lit, &f.depth, &f.motion, &f.fog, &f.dofY, &f.dofX, &f.target})
        if (!p->storage) return refuse("storage_unknown");
    if (!f.block) return refuse("storage_unknown");
    const std::array<u64, 3> written{f.dofY.storage, f.dofX.storage, f.target.storage};
    const std::array<u64, 5> inputs{f.lit.storage, f.depth.storage, f.motion.storage, f.fog.storage, f.block};
    for (unsigned i = 0; i < written.size(); i++) {
        for (unsigned j = 0; j < i; j++) if (written[i] == written[j]) return refuse("targets_share_storage");
        if (std::ranges::find(inputs, written[i]) != inputs.end()) return refuse("target_is_an_input");
    }
    const auto wy = PlanPost(DofY, bytes, y), wx = PlanPost(DofX, bytes, x), w1 = PlanPost(Post1, bytes, p1);
    if (!wy || !wx || !w1) return refuse("shape_without_a_rule");
    if (wy->writeBuffers || wy->writeImages != 4u || wx->writeBuffers || wx->writeImages != 4u || w1->writeBuffers || w1->writeImages != 1u)
        return refuse("rule_writes");
    if (!Covers(*wy, f.dofY.shape, 8, 8) || !Covers(*wx, f.dofX.shape, 8, 8) || !Covers(*w1, f.target.shape, 8, 8)) return refuse("groups_short");
    if (f.interval == NotKnown || f.lit.made != f.interval) return refuse("lit_not_this_interval");
    if (f.depth.made != f.interval) return refuse("depth_not_this_interval");
    ResourceTable table({1, 1, 1});
    // imports (the game's, published before the stage), the two scratch targets (read inside the stage only) and T (read by the next interval)
    Declare(table, Lit, f.lit.storage, &f.lit, 0, Owner::Borrowed);
    Declare(table, Depth, f.depth.storage, &f.depth, 0, Owner::Borrowed);
    Declare(table, Motion, f.motion.storage, &f.motion, 0, Owner::Borrowed);
    Declare(table, Fog, f.fog.storage, &f.fog, 0, Owner::Borrowed);
    Declare(table, AsyncBlock, f.block, nullptr, 0, Owner::Borrowed);
    Declare(table, YScratch, f.dofY.storage, &f.dofY, 1, Owner::Scratch);
    Declare(table, XScratch, f.dofX.storage, &f.dofX, 2, Owner::Scratch);
    Declare(table, Target, f.target.storage, &f.target, 3, Owner::Persistent);
    PostAsyncPlan plan{.passes = {{
                           {"depth of field y", {Read(AsyncBlock), Read(Lit), Read(Depth), Whole(YScratch)}},
                           {"depth of field x", {Read(AsyncBlock), Read(YScratch), Read(Depth), Whole(XScratch)}},
                           {"post 1", {Read(AsyncBlock), Read(XScratch), Read(Motion), Read(Depth), Read(Fog), Whole(Target)}},
                       }},
                       .compute = {*wy, *wx, *w1}};
    const std::vector<PassDecl> passes(plan.passes.begin(), plan.passes.end());
    auto made = PlanFrame(passes, table);
    if (!ok(made)) return Detail() = Said(std::get<Refusal>(made)), refuse("frame_plan_refused");
    plan.frame = std::move(std::get<FramePlan>(made));
    if (plan.frame.steps.size() != 3) return refuse("frame_plan_steps");
    for (u32 i = 0; i < 3; i++) if (plan.frame.steps[i].pass != i || plan.frame.steps[i].lane != Lane::Graphics) return refuse("frame_plan_order");
    return plan;
}

/// Post 2 for one interval, or why not. Refused as above, and: an interval that is not the one after the picture's, a colour input that is not
/// this interval's AA output, a bloom that is not the picture's (the interval before: the bloom chain of this interval runs after Post 2 and writes
/// the same texture). The bloom is read as five levels, all of them published before the stage.
inline std::optional<PostFinishPlan> PlanPostFinish(const FinishFacts& f, const char*& why) {
    using namespace render;
    using namespace post_detail;
    const auto refuse = [&](const char* text) -> std::optional<PostFinishPlan> { why = text; return {}; };
    if (f.blockBytes != 608) return refuse("block_size");
    for (const auto* p : {&f.colour, &f.bloom, &f.remap0, &f.remap1, &f.target})
        if (!p->storage) return refuse("storage_unknown");
    if (!f.block) return refuse("storage_unknown");
    const std::array<u64, 1> bytes{608};
    const std::array<PostView, 5> views{ViewOf(f.target), ViewOf(f.colour), ViewOf(f.bloom), ViewOf(f.remap0), ViewOf(f.remap1)};
    for (const u64 s : {f.colour.storage, f.bloom.storage, f.remap0.storage, f.remap1.storage, f.block})
        if (s == f.target.storage) return refuse("target_is_an_input");
    const auto w = PlanPost(Post2, bytes, views);
    if (!w) return refuse("shape_without_a_rule");
    if (w->writeBuffers || w->writeImages != 1u) return refuse("rule_writes");
    if (!Covers(*w, f.target.shape, 16, 8)) return refuse("groups_short");
    if (f.interval == NotKnown || f.picture == NotKnown || f.interval != f.picture + 1) return refuse("not_the_next_interval");
    if (f.colour.made != f.interval) return refuse("colour_not_this_interval");
    if (f.bloom.made == NotKnown || f.bloom.made != f.picture) return refuse("bloom_not_of_the_picture");
    ResourceTable table({1, 1, 1});
    Declare(table, Colour, f.colour.storage, &f.colour, 0, Owner::Borrowed);
    Declare(table, Bloom, f.bloom.storage, &f.bloom, 0, Owner::Persistent);
    Declare(table, Remap0, f.remap0.storage, &f.remap0, 0, Owner::Borrowed);
    Declare(table, Remap1, f.remap1.storage, &f.remap1, 0, Owner::Borrowed);
    Declare(table, GraphicsBlock, f.block, nullptr, 0, Owner::Borrowed);
    Declare(table, Target, f.target.storage, &f.target, 1, Owner::Persistent);
    PassUse bloom = Read(Bloom);
    bloom.part.mip = 0, bloom.part.mip_end = f.bloom.levels, bloom.part.layer_end = 1;
    PostFinishPlan plan{.pass = {"post 2", {Read(GraphicsBlock), Read(Colour), bloom, Read(Remap0), Read(Remap1), Whole(Target)}}, .compute = *w};
    const std::array<PassDecl, 1> passes{plan.pass};
    auto made = PlanFrame(passes, table);
    if (!ok(made)) return Detail() = Said(std::get<Refusal>(made)), refuse("frame_plan_refused");
    plan.frame = std::move(std::get<FramePlan>(made));
    if (plan.frame.steps.size() != 1) return refuse("frame_plan_steps");
    return plan;
}

/// The passes of one interval that touch the stage's resources, in the order the port runs them, with the game's neighbours as stand-ins:
///   0 AA (S24) reads T, writes S (its colour output) | 1 Post 2 | 2 the late draws (S26..S28) over T | 3 the display conversion reads T |
///   4 the bloom chain writes mips 0..3 of the bloom texture | 5 depth of field y | 6 x | 7 Post 1 writes T
/// The stand-ins are conservative: AA and the late draws keep what was in their targets. `finish` finishes the picture of the interval before
/// `async`'s (both run in `async.interval`). `before`: what earlier intervals left on the queue (a plan's `after`). Refused like the two halves,
/// and where the frame planner refuses: with `carry` saying T or the bloom do not survive the frame mark, the read before the first write of the
/// interval has nothing to read.
struct PostIntervalPlan {
    std::vector<render::PassDecl> passes;
    render::FramePlan frame;
};
enum : u32 { IntervalAa, IntervalPost2, IntervalLateDraws, IntervalDisplay, IntervalBloom, IntervalDofY, IntervalDofX, IntervalPost1, IntervalPasses };
inline std::optional<PostIntervalPlan> PlanPostInterval(const PostFacts& a, const FinishFacts& b, const char*& why, const render::Carried& before = {},
                                                        const PostCarry& carry = {}) {
    using namespace render;
    using namespace post_detail;
    const auto refuse = [&](const char* text) -> std::optional<PostIntervalPlan> { why = text; return {}; };
    const auto async = PlanPostAsync(a, why);
    if (!async) return {};
    const auto finish = PlanPostFinish(b, why);
    if (!finish) return {};
    if (a.interval != b.interval) return refuse("halves_of_two_intervals");
    if (a.target.storage != b.target.storage) return refuse("post_targets_differ");
    ResourceTable table({1, 1, a.interval});
    Declare(table, Lit, a.lit.storage, &a.lit, 0, Owner::Borrowed);
    Declare(table, Depth, a.depth.storage, &a.depth, 0, Owner::Borrowed);
    Declare(table, Motion, a.motion.storage, &a.motion, 0, Owner::Borrowed);
    Declare(table, Fog, a.fog.storage, &a.fog, 0, Owner::Borrowed);
    Declare(table, AsyncBlock, a.block, nullptr, 0, Owner::Borrowed);
    Declare(table, GraphicsBlock, b.block, nullptr, 0, Owner::Borrowed);
    Declare(table, Remap0, b.remap0.storage, &b.remap0, 0, Owner::Borrowed);
    Declare(table, Remap1, b.remap1.storage, &b.remap1, 0, Owner::Borrowed);
    Declare(table, YScratch, a.dofY.storage, &a.dofY, IntervalDofY + 1, Owner::Scratch);
    Declare(table, XScratch, a.dofX.storage, &a.dofX, IntervalDofX + 1, Owner::Scratch);
    // (AA's target: the stand-in keeps what was there, so it is published before the interval and AA's write is the version Post 2 reads)
    Declare(table, Colour, b.colour.storage, &b.colour, 0, Owner::Borrowed);
    Declare(table, Display, Own + 1, &b.target, IntervalDisplay + 1, Owner::Borrowed);
    // T: Post 1's picture of the interval before, read by AA before Post 2 writes the texture again
    Declare(table, Target, a.target.storage, &a.target, carry.target ? 0 : IntervalPost2 + 1, Owner::Persistent);
    // the bloom: the picture's, read by Post 2 before this interval's chain writes it again; its fifth level is written by nobody here
    Declare(table, Bloom, b.bloom.storage, &b.bloom, carry.bloom ? 0 : IntervalBloom + 1, Owner::Persistent, carry.bloomMips);
    PassUse bloomRead = Read(Bloom);
    bloomRead.part.mip = 0, bloomRead.part.mip_end = b.bloom.levels, bloomRead.part.layer_end = 1;
    PassUse bloomWrite = Whole(Bloom);
    bloomWrite.part.mip = 0, bloomWrite.part.mip_end = 4, bloomWrite.part.layer_end = 1;
    PassUse aaWrite = Whole(Colour, Stage::ColorTarget), lateDraws = Whole(Target, Stage::ColorTarget);
    aaWrite.keeps = lateDraws.keeps = true;
    PostIntervalPlan plan;
    plan.passes = {
        {"AA (the game's)", {Read(Target, Stage::Pixel), aaWrite}},
        finish->pass,
        {"late draws over T (the game's)", {lateDraws}},
        {"display conversion (the game's)", {Read(Target, Stage::Pixel), Whole(Display, Stage::ColorTarget)}},
        {"bloom chain (the bloom stage's)", {bloomWrite}},
        async->passes[0], async->passes[1], async->passes[2],
    };
    auto made = PlanFrame(plan.passes, table, {}, before);
    if (!ok(made)) return Detail() = Said(std::get<Refusal>(made)), refuse("frame_plan_refused");
    plan.frame = std::move(std::get<FramePlan>(made));
    if (plan.frame.steps.size() != IntervalPasses) return refuse("frame_plan_steps");
    for (u32 i = 0; i < IntervalPasses; i++) if (plan.frame.steps[i].pass != i) return refuse("frame_plan_order");
    return plan;
}
} // namespace frame_passes
