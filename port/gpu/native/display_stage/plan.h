// SPDX-License-Identifier: GPL-2.0-or-later
// The display stage of one interval as one plan: our SMAA (S24 mode 2, three draws), Post 2 (cc9d059f) with the picture's bloom, the game's
// overlays and UI over T (S26..S28, declared and never ours), the HDR display conversion (PS_ConvertHDR) and the hand-off of the display image to
// the port's presenter (FSR or the post effects, the swap chain: never ours). Header only and engine-free, like post_live/plan.h and bloom/plan.h.
//
// What the game runs on the graphics context of interval f+1, finishing picture f (recording m4ref1, trace layouts11; ledger
// post-chain-spans-two-intervals-20261219, m4-hdr-display-20261219):
//   edges 0ea3ec8b/248ce988 reads T                      -> E   (cleared first; writes R and G only)
//   weights 0a449aef/f485cf34 reads E, area, search      -> W   (cleared first)
//   blend 0811cca2/9337244f reads W (descriptor 0) and T  -> S   (context slots 1 and 0: descriptor order is not slot order)
//   Post 2 reads S, the bloom of picture f (mip 0), the two lookup tables -> T
//   S26..S28 draw items, overlay lists and UI sprites into T (S + 0x1520's view) -- none in the cave recordings
//   the HDR conversion reads T (rsp + 0x310) and writes the display image: A2R10G10B10 storage (58) drawn through an A2B10G10R10 view (64)
//   the presenter samples the display image in a later submission
// T holds Post 1's picture f across the frame mark (written on the async context of interval f) until AA has read it, then Post 2's.
//
// Ours in this plan: which commands, their order, the programs, every image in every slot, the version decisions and the barriers. Still the game's:
// storage, the quality tables and shaders, the 144-byte SMAA user block, the 608-byte post block, the HDR white level, samplers, state objects, the
// overlay and UI draws, the context and the submit. The presenter (FSR, post effects, swap chain, present) keeps its own authority.
#pragma once
#include <array>
#include <optional>
#include <string>
#include <vector>
#include "frame_passes/hdr.h"
#include "post_live/plan.h"

namespace display_stage {
using frame_passes::u32;
using frame_passes::u64;
using frame_passes::Image;
using frame_passes::NotKnown;
using frame_passes::PostPicture;
namespace pd = frame_passes::post_detail;

/// Vulkan format numbers as the recordings and the trace have them
inline constexpr u32 SceneFormat = 122;          ///< B10G11R11_UFLOAT: T, S, the edges
inline constexpr u32 WeightsFormat = 37;         ///< R8G8B8A8_UNORM
inline constexpr u32 DisplayStorageFormat = 58;  ///< A2R10G10B10_UNORM: the console's layout, what the presenter samples
inline constexpr u32 DisplayViewFormat = 64;     ///< A2B10G10R10_UNORM: the attachment view (native_vkb_objects.cpp format 101)

/// S24 in SMAA mode 2 (the only AA mode the game's data selects: KB AA-MODE-DATA)
struct AaFacts {
    u32 mode{};          ///< rsp + 0x94: 2 = SMAA
    u32 kind{};          ///< settings + 0x230: 2 = SMAA 1x; 3 = T2x (temporal, another program and a resolve)
    bool c8{};           ///< the C8 Post family owns S24's draws
    bool checkerboard{}; ///< render device + 0x8930
    PostPicture source;  ///< T as the edge and blend draws sample it; made: the interval whose Post 1 left it
    PostPicture area, search;
    PostPicture edges, weights; ///< S + 0x90 [k] + 0x60, E[4] + 0x50: cleared by the game before the draws
    PostPicture target;  ///< S, the blend's target: Post 2's t0
    std::array<u32, 3> vertex{}, fragment{}; ///< shader identities of the three draws
};
/// What S26..S28 will draw over T in this interval (counts of the view's lists; the native_render_scene.cpp offsets)
struct OverlayFacts {
    bool known{};       ///< all counts were read for this view and interval
    u32 items{};        ///< S26 + 0x690
    u32 slotPasses{};   ///< S26 + 0x618, + 0x630 (shadow slot passes 0x11 / 0x12)
    u32 lists{};        ///< S27 + 0x648, + 0x5d0, + 0x5e8
    u32 extra{};        ///< after S27: + 0x3d0 with render device + 0x12c bit 5
    u32 uiList{};       ///< S28 + 0x600
    u32 sprites{};      ///< S28 + 0x678 (batches of + 0x670)
    u64 target{};       ///< the storage S26..S28 draw into (S + 0x1520's texture); 0: not known
    [[nodiscard]] constexpr bool Empty() const { return items + slotPasses + lists + extra + uiList + sprites == 0; }
};
/// The display conversion after S28 (RenderScene's HDR tail; KB HDR-OUTPUT-PASS-1209)
struct HdrFacts {
    bool route{};        ///< + 0x18a51 set and no checkerboard: the internal HDR route, which the cave takes
    bool display{};      ///< + 0x3c8: the four display targets of + 0x2f8 (otherwise a view's slot of the final set)
    bool upscaling{};    ///< an upscaler (FSR, DLSS, XeSS) takes the enlarge point (RunUpscaleHdr): never ours
    float white{};       ///< + 0x18a60, uploaded into the 16-byte block + 0x18a70
    PostPicture source;  ///< rsp + 0x310: S + 0x1510 after the post chain, i.e. T
    PostPicture display_image; ///< shape and storage format of the display image (+ 0x2f8's first target)
    u32 view_format{};   ///< the format of the view the conversion draws through
};
struct DisplayFacts {
    u64 interval{NotKnown}, picture{NotKnown};
    AaFacts aa;
    frame_passes::FinishFacts post2; ///< colour.made is decided here: our blend of this interval makes it
    OverlayFacts overlays;
    HdrFacts hdr;
    bool allowOverlays{}; ///< declare the game's overlay draws as a writer of T between Post 2 and the conversion; otherwise any refuses the stage
};

enum : u32 { StepEdges, StepWeights, StepBlend, StepPost2, StepOverlays, StepHdr, StepPresenter, Steps };
inline constexpr std::array<const char*, Steps> StepNames{"SMAA edges", "SMAA weights", "SMAA blend", "post 2", "overlays and UI (the game's)",
                                                         "HDR display conversion", "presenter (the port's)"};
struct DisplayPlan {
    frame_passes::Finish smaa;
    frame_passes::PostFinishPlan post2;
    frame_passes::HdrOutput hdr;
    bool overlays{}; ///< the game's overlay draws are declared (StepOverlays writes T); otherwise that step touches nothing
    std::vector<render::PassDecl> passes; ///< Steps passes in step order
    render::FramePlan frame;
};

namespace keys {
using render::Key;
/// Roles the post stage does not have. Same role, same key in every interval (pd::KeyOf for T, S, the bloom, the tables, the display)
enum : u32 { Edges = 40, Weights, Area, Search, Metrics, UserBlock, Clip, HdrBlock, OverlayInputs };
inline Key Of(u32 role) { return Key{1, role, 1, render::Kind::Resource}; }
inline Key T() { return pd::KeyOf(pd::Target); }
inline Key S() { return pd::KeyOf(pd::Colour); }
inline Key Display() { return pd::KeyOf(pd::Display); }
inline frame_passes::AaKeys Aa() { return {{T(), Of(Area), Of(Search), Of(Edges), Of(Weights), S()}, Of(Metrics), Of(UserBlock), Of(Clip)}; }
inline void Declare(render::ResourceTable& t, u32 role, u64 storage, const PostPicture* p, u32 writer, render::Owner owner) {
    pd::Declare(t, static_cast<pd::Role>(role), storage, p, writer, owner);
}
} // namespace keys

namespace detail {
inline frame_passes::FinishInputs SmaaInputs(const AaFacts& a) {
    frame_passes::FinishInputs in{a.source.shape, a.area.shape, a.search.shape, a.target.shape, a.edges.shape, a.weights.shape, {}, a.vertex, a.fragment};
    in.storage = {a.source.storage, a.area.storage, a.search.storage, a.edges.storage, a.weights.storage, a.target.storage};
    return in;
}
/// The seven passes of the stage, with the resources of the facts in `table` (writers by step + 1 + `base`)
inline std::vector<render::PassDecl> Passes(const frame_passes::Finish& smaa, const frame_passes::PostFinishPlan& post2, bool overlays) {
    using render::Stage;
    std::vector<render::PassDecl> p;
    const auto aa = frame_passes::Declare(smaa, keys::Aa());
    p.assign(aa.begin(), aa.end());
    p.push_back(post2.pass);
    render::PassDecl late{StepNames[StepOverlays], {}};
    if (overlays) {
        render::PassUse write{keys::T(), Stage::ColorTarget, true};
        write.keeps = true; // (blended items over the picture: what was there stays where nothing is drawn)
        late.uses = {{keys::Of(keys::OverlayInputs), Stage::Pixel}, write};
    }
    p.push_back(std::move(late));
    p.push_back(frame_passes::DeclareHdr(keys::T(), keys::Of(keys::HdrBlock), keys::Of(keys::Clip), keys::Display()));
    p.push_back({StepNames[StepPresenter], {{keys::Display(), Stage::Pixel}}});
    return p;
}
inline void Table(render::ResourceTable& t, const DisplayFacts& f, bool overlays, u32 base) {
    using render::Owner;
    const auto& a = f.aa;
    const auto& b = f.post2;
    // T arrives with Post 1's picture (published before the stage, or carried from the interval's own Post 1 by the caller)
    pd::Declare(t, pd::Target, b.target.storage, &b.target, 0, Owner::Persistent);
    keys::Declare(t, keys::Area, a.area.storage, &a.area, 0, Owner::Borrowed);
    keys::Declare(t, keys::Search, a.search.storage, &a.search, 0, Owner::Borrowed);
    keys::Declare(t, keys::Edges, a.edges.storage, &a.edges, base + StepEdges + 1, Owner::Scratch);
    keys::Declare(t, keys::Weights, a.weights.storage, &a.weights, base + StepWeights + 1, Owner::Scratch);
    pd::Declare(t, pd::Colour, a.target.storage, &a.target, base + StepBlend + 1, Owner::Scratch);
    keys::Declare(t, keys::Metrics, pd::Own + 10, nullptr, 0, Owner::Borrowed);
    keys::Declare(t, keys::UserBlock, pd::Own + 11, nullptr, 0, Owner::Borrowed);
    keys::Declare(t, keys::Clip, pd::Own + 12, nullptr, 0, Owner::Borrowed);
    keys::Declare(t, keys::HdrBlock, pd::Own + 13, nullptr, 0, Owner::Borrowed);
    if (overlays) keys::Declare(t, keys::OverlayInputs, pd::Own + 14, nullptr, 0, Owner::Borrowed);
    pd::Declare(t, pd::Bloom, b.bloom.storage, &b.bloom, 0, Owner::Persistent);
    pd::Declare(t, pd::Remap0, b.remap0.storage, &b.remap0, 0, Owner::Borrowed);
    pd::Declare(t, pd::Remap1, b.remap1.storage, &b.remap1, 0, Owner::Borrowed);
    pd::Declare(t, pd::GraphicsBlock, b.block, nullptr, 0, Owner::Borrowed);
    // the display image is the presenter's storage: we write it whole, the presenter reads it
    pd::Declare(t, pd::Display, f.hdr.display_image.storage, &f.hdr.display_image, base + StepHdr + 1, Owner::Borrowed);
}
/// Everything but the frame planner: the three sub-plans of the stage, or why not
struct Parts {
    frame_passes::Finish smaa;
    frame_passes::PostFinishPlan post2;
    frame_passes::HdrOutput hdr;
    bool overlays{};
};
inline std::optional<Parts> Decide(const DisplayFacts& f, const char*& why) {
    const auto refuse = [&](const char* text) -> std::optional<Parts> { why = text; return {}; };
    const auto& a = f.aa;
    const auto& h = f.hdr;
    if (f.interval == NotKnown || f.picture == NotKnown || f.interval != f.picture + 1 || f.post2.interval != f.interval || f.post2.picture != f.picture)
        return refuse("not_the_next_interval");
    if (a.checkerboard || !h.route) return refuse("output_route");
    if (a.c8) return refuse("aa_c8_owner");
    if (a.mode != 2 || a.kind != 2) return refuse("aa_mode");
    for (const auto* p : {&a.source, &a.area, &a.search, &a.edges, &a.weights, &a.target, &h.source, &h.display_image})
        if (!p->storage) return refuse("storage_unknown");
    const auto smaa = frame_passes::PlanFinish(a.mode, detail::SmaaInputs(a));
    if (!smaa) return refuse("aa_shape");
    // T: what AA samples is what Post 2 writes and what the conversion samples (one texture holds both pictures in turn)
    if (a.source.storage != f.post2.target.storage) return refuse("aa_source_not_post_target");
    if (a.source.made == NotKnown || a.source.made != f.picture) return refuse("aa_source_not_the_picture");
    // S: what our blend writes is what Post 2 samples
    if (a.target.storage != f.post2.colour.storage || !(a.target.shape == f.post2.colour.shape)) return refuse("aa_target_not_post_colour");
    frame_passes::FinishFacts b = f.post2;
    b.colour.made = f.interval;
    const auto post2 = frame_passes::PlanPostFinish(b, why);
    if (!post2) return {};
    // S26..S28
    const auto& o = f.overlays;
    if (!o.known) return refuse("overlays_unknown");
    if (!o.Empty() && !f.allowOverlays) return refuse("overlays_present");
    if (!o.Empty() && o.target != f.post2.target.storage) return refuse("overlay_target_not_t");
    // the conversion
    if (h.upscaling) return refuse("hdr_upscaling");
    if (!h.display) return refuse("hdr_not_display");
    if (h.source.storage != f.post2.target.storage) return refuse("hdr_source_not_t");
    if (h.display_image.shape.format != DisplayStorageFormat || h.view_format != DisplayViewFormat) return refuse("display_format");
    for (const u64 s : {a.source.storage, a.area.storage, a.search.storage, a.edges.storage, a.weights.storage, a.target.storage, b.bloom.storage,
                        b.remap0.storage, b.remap1.storage, b.block})
        if (s == h.display_image.storage) return refuse("display_is_an_input");
    // (PlanHdr takes the attachment's format: the view's)
    const Image view{h.display_image.shape.width, h.display_image.shape.height, h.view_format, h.display_image.shape.depth};
    const auto hdr = frame_passes::PlanHdr({h.source.shape, view, h.source.storage, h.display_image.storage, h.white, h.upscaling});
    if (!hdr) return refuse("hdr_shape");
    return Parts{*smaa, *post2, *hdr, !o.Empty()};
}
} // namespace detail

/// The stage for one interval, or why not (a static text). Refused, in this order: an interval that is not the one after the picture's, another
/// output route (no internal HDR, the checkerboard), S24 owned by the C8 Post family, an AA mode other than SMAA 1x, storage nobody can name, AA
/// shapes, formats or programs without a rule (frame_passes::PlanFinish), an AA source that is not T or not Post 1's picture of the interval before,
/// an AA target that is not what Post 2 samples, Post 2's own refusals (frame_passes::PlanPostFinish: the bloom must be the picture's), overlay counts
/// not known, overlays present without `allowOverlays` or drawn into something other than T, an upscaler at the enlarge point, a conversion into a
/// view's slot instead of the display targets, a conversion of something other than T, a display image that is not 58 behind a 64 view, a display
/// image that is also an input, shapes or a white level without a rule (frame_passes::PlanHdr), and whatever the frame planner refuses.
/// `before`: what earlier work left on the queue (the async half's plan `after`, carrying Post 1's write of T): the edges then wait for it.
inline std::optional<DisplayPlan> PlanDisplay(const DisplayFacts& f, const char*& why, const render::Carried& before = {}) {
    using namespace render;
    const auto parts = detail::Decide(f, why);
    if (!parts) return {};
    DisplayPlan plan{.smaa = parts->smaa, .post2 = parts->post2, .hdr = parts->hdr, .overlays = parts->overlays};
    plan.passes = detail::Passes(plan.smaa, plan.post2, plan.overlays);
    // Completion is keyed by frame, the second field of FrameStamp.
    ResourceTable table({.load=1, .frame=f.interval, .material=1});
    detail::Table(table, f, plan.overlays, 0);
    auto made = PlanFrame(plan.passes, table, {}, before);
    if (!ok(made)) return pd::Detail() = pd::Said(std::get<Refusal>(made)), why = "frame_plan_refused", std::nullopt;
    plan.frame = std::move(std::get<FramePlan>(made));
    if (plan.frame.steps.size() != Steps) return why = "frame_plan_steps", std::nullopt;
    for (u32 i = 0; i < Steps; i++)
        if (plan.frame.steps[i].pass != i || plan.frame.steps[i].lane != Lane::Graphics) return why = "frame_plan_order", std::nullopt;
    return plan;
}

/// One whole interval: the display stage finishing picture f, then the game's bloom chain (stand-in) and our depth of field and Post 1 of picture
/// f+1 (post_live/plan.h), all on the order the port runs them. It is the lifetime contract across the frame mark: T keeps Post 1's picture for the
/// next interval's AA, the bloom keeps the picture's levels for the next Post 2, and the display image the presenter read before is written again
/// only after that read (`before`: the `after` of the interval before). The deliberate wrong answers of `carry` are negative controls.
struct DisplayCarry {
    bool target{true};  ///< T holds Post 1's picture over the frame mark (else: made fresh by this interval's Post 2)
    bool bloom{true};   ///< the bloom holds the picture's levels over the frame mark (else: made fresh by this interval's chain)
};
enum : u32 { IntervalBloomChain = Steps, IntervalDofY, IntervalDofX, IntervalPost1, IntervalSteps };
struct DisplayIntervalPlan {
    std::vector<render::PassDecl> passes;
    render::FramePlan frame;
};
inline std::optional<DisplayIntervalPlan> PlanDisplayInterval(const DisplayFacts& f, const frame_passes::PostFacts& async, const char*& why,
                                                              const render::Carried& before = {}, const DisplayCarry& carry = {}) {
    using namespace render;
    using pd::Read, pd::Whole;
    const auto parts = detail::Decide(f, why);
    if (!parts) return {};
    const auto half = frame_passes::PlanPostAsync(async, why);
    if (!half) return {};
    if (async.interval != f.interval) return why = "halves_of_two_intervals", std::nullopt;
    if (async.target.storage != f.post2.target.storage) return why = "post_targets_differ", std::nullopt;
    DisplayIntervalPlan plan;
    plan.passes = detail::Passes(parts->smaa, parts->post2, parts->overlays);
    PassUse bloomWrite = Whole(pd::Bloom);
    bloomWrite.part.mip = 0, bloomWrite.part.mip_end = 4, bloomWrite.part.layer_end = 1;
    plan.passes.push_back({"bloom chain (the bloom stage's)", {bloomWrite}});
    for (const auto& p : half->passes) plan.passes.push_back(p);
    ResourceTable table({.load=1, .frame=f.interval, .material=1});
    detail::Table(table, f, parts->overlays, 0);
    // the async half's resources
    pd::Declare(table, pd::Lit, async.lit.storage, &async.lit, 0, Owner::Borrowed);
    pd::Declare(table, pd::Depth, async.depth.storage, &async.depth, 0, Owner::Borrowed);
    pd::Declare(table, pd::Motion, async.motion.storage, &async.motion, 0, Owner::Borrowed);
    pd::Declare(table, pd::Fog, async.fog.storage, &async.fog, 0, Owner::Borrowed);
    pd::Declare(table, pd::AsyncBlock, async.block, nullptr, 0, Owner::Borrowed);
    pd::Declare(table, pd::YScratch, async.dofY.storage, &async.dofY, IntervalDofY + 1, Owner::Scratch);
    pd::Declare(table, pd::XScratch, async.dofX.storage, &async.dofX, IntervalDofX + 1, Owner::Scratch);
    // the deliberate wrong answers: T or the bloom made fresh in this interval, so the stage's first read of them has nothing to read
    if (!carry.target) pd::Declare(table, pd::Target, f.post2.target.storage, &f.post2.target, StepPost2 + 1, Owner::Persistent);
    if (!carry.bloom) pd::Declare(table, pd::Bloom, f.post2.bloom.storage, &f.post2.bloom, IntervalBloomChain + 1, Owner::Persistent);
    auto made = PlanFrame(plan.passes, table, {}, before);
    if (!ok(made)) return pd::Detail() = pd::Said(std::get<Refusal>(made)), why = "frame_plan_refused", std::nullopt;
    plan.frame = std::move(std::get<FramePlan>(made));
    if (plan.frame.steps.size() != IntervalSteps) return why = "frame_plan_steps", std::nullopt;
    for (u32 i = 0; i < IntervalSteps; i++) if (plan.frame.steps[i].pass != i) return why = "frame_plan_order", std::nullopt;
    return plan;
}
} // namespace display_stage
