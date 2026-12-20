// SPDX-License-Identifier: GPL-2.0-or-later
// The display stage as native commands over named resources: for each command its kind, programs, target, what sits in each of the game's
// context slots, which recompiled descriptor reads which slot, its constants, where the game keeps the state and shaders it inherits, and its
// context. The offline replay (tests/m4/display_stage/display_replay.cpp) binds exactly this; a live path fills Core::FrameFullscreen::DrawFacts
// (frame_passes/fullscreen.h) and Core::PostOwn's Post 2 command (post_live/stage.h) from it.
//
// Descriptor order is not slot order. The recompiled programs bind images in their own order; the game fills context slots (ctx + 0x980 + 8 * n
// for the pixel stage). The blend program's descriptor 0 is the weights, from context slot 1 (frame_passes::ContextSlot). Post 2's recorded order
// is u0, t0, t3, t6, t7 (post_live/stage.h SlotOf). Every binding is checked against both the slot and the recorded view.
#pragma once
#include "display_stage/plan.h"
#include "post_live/stage.h"

namespace display_stage {
enum class Role : std::uint8_t { None, T, Area, Search, Edges, Weights, S, Display, Bloom, Remap0, Remap1 };
inline constexpr std::array<const char*, 11> RoleNames{"none", "T", "area", "search", "edges", "weights", "S", "display", "bloom", "remap 0", "remap 1"};
enum class Kind : std::uint8_t { Draw, Dispatch, GameDraws, Handoff };
/// Constant blocks: who fills them, and where the game keeps them
enum class Block : std::uint8_t {
    None,
    SmaaMetrics, ///< 32 bytes: four zeros (no subsample indices for kind 2), 1/w, 1/h, w, h; S + 0xb0 into the CB S + 0xd0, bound at ctx + 0x290 and
                 ///< + 0x310 (vertex and pixel stage slot 2). Ours: frame_passes::Smaa computes it, S24's planned branch already writes it.
    SmaaUser,    ///< the weights pass's 144-byte quality block: the game's (bound as the game binds it)
    Hdr,         ///< 16 bytes: the white level + 0x18a60, three zeros; UpdateSubresource into + 0x18a70, bound at ctx + 0x310. The game's value.
    Post,        ///< the graphics context's 608-byte cb7 of Post 2: the game's (the picture's block)
};
/// Where the game keeps a shader: render device + field, or + field + 0x10 * table[quality] (a table of the game's image, Ghidra address)
struct ShaderField {
    u64 field{}, quality_table{};
};
/// A zero offset inherits the current state. HdrOutput uses the global
/// device for depth/stencil, even though raster and blend use its argument.
enum class StateBase : std::uint8_t { Device, Smaa, GlobalDevice };
struct StateField {
    u64 field{};
    StateBase base{};
};
struct Command {
    u32 step{};
    Kind kind{};
    u32 vs{}, ps{};                 ///< draws: shader identities (frame_passes::Smaa / PlanHdr); dispatches: ps holds the compute program
    ShaderField vs_field{}, ps_field{};
    Role target{};
    u32 target_format{}, view_format{};
    bool cleared{};                 ///< the game clears the target to zero before the draws (ClearRtv)
    u32 write_mask{0xf};            ///< channels the program defines (the edge program stores R and G only: B is undefined)
    std::array<Role, 3> slots{};    ///< pixel stage context slots 0..2
    u32 inputs{};
    std::array<u32, 3> descriptor_slot{}; ///< recompiled descriptor i reads context slot descriptor_slot[i]
    Block vs_block{}, ps_block{}, ps_block2{}; ///< shader inputs, independent of context writes left for later draws
    StateField blend{}, raster{}, depth_stencil{};
    u32 samplers{};                 ///< pixel shader reads, bit per slot. Smaa's writes to slots 10/11 are separate context side effects.
    u64 viewport{};                 ///< 1: the SMAA object's size S + 0x100; 2: the display viewport (rsp + 0x330 / + 0x320)
};
/// Deliberate faults of the table, for the replay's negative controls (each has to fail at a picture and nowhere else)
namespace Fault {
enum : u32 {
    SlotOrder = 1,      ///< take recorded descriptor order as slot order: the blend reads T as its weights and the weights as T
    BlendEdges = 2,     ///< the blend reads the edges where the weights belong (a skipped link of the chain)
    HdrReadsS = 4,      ///< the conversion samples S (AA's output) instead of T (Post 2's): the wrong resource identity
    ShortHdr = 8,       ///< the conversion's viewport covers the upper half only: the display is not written whole
    ShortPost2 = 16,    ///< post_live Fault::ShortPost2
};
}
struct Table {
    std::array<Command, Steps> steps{};
    Core::PostOwn::FinishStage post2;
};
/// The commands of a plan. The overlay and presenter steps are the game's and the port's: described, never issued by us.
inline std::optional<Table> CommandsFor(const DisplayPlan& plan, const DisplayFacts& f, const char*& why, u32 fault = 0) {
    using R = Role;
    Table t;
    auto colour = f.post2;
    colour.colour.made = f.interval; // (our blend of this interval makes it: PlanDisplay checked the storage)
    const auto post2 = Core::PostOwn::FinishStageFor(colour, why, (fault & Fault::ShortPost2) ? Core::PostOwn::Fault::ShortPost2 : 0);
    if (!post2) return {};
    t.post2 = *post2;
    const auto& d = plan.smaa.draws;
    const auto slotOf = [&](u32 step, u32 descriptor) {
        return (fault & Fault::SlotOrder) ? descriptor : frame_passes::ContextSlot(d[step], descriptor);
    };
    // S24 SMAA mode 2, kind 2 (native_render_scene.cpp Smaa): shaders by quality q = settings + 0x234
    t.steps[StepEdges] = {.step = StepEdges, .kind = Kind::Draw, .vs = d[0].vertex, .ps = d[0].fragment, .vs_field = {0x888, 0}, .ps_field = {0x8e8, 0x025dd760},
                          .target = R::Edges, .target_format = SceneFormat, .view_format = SceneFormat, .cleared = true, .write_mask = 0x3,
                          .slots = {R::T}, .inputs = 1, .descriptor_slot = {slotOf(0, 0)}, .vs_block = Block::SmaaMetrics,
                          .blend = {0xe0, StateBase::Smaa}, .samplers = 0x1, .viewport = 1};
    t.steps[StepWeights] = {.step = StepWeights, .kind = Kind::Draw, .vs = d[1].vertex, .ps = d[1].fragment, .vs_field = {0x3f8, 0x025dd76c},
                            .ps_field = {0x8e8, 0x025dd778}, .target = R::Weights, .target_format = WeightsFormat, .view_format = WeightsFormat,
                            .cleared = true, .slots = {R::Edges, R::Area, R::Search}, .inputs = 3,
                            .descriptor_slot = {slotOf(1, 0), slotOf(1, 1), slotOf(1, 2)}, .vs_block = Block::SmaaMetrics,
                            .ps_block = Block::SmaaMetrics, .ps_block2 = Block::SmaaUser, .blend = {0xe0, StateBase::Smaa}, .samplers = 0x4, .viewport = 1};
    t.steps[StepBlend] = {.step = StepBlend, .kind = Kind::Draw, .vs = d[2].vertex, .ps = d[2].fragment, .vs_field = {0x898, 0}, .ps_field = {0xf48, 0},
                          .target = R::S, .target_format = SceneFormat, .view_format = SceneFormat,
                          .slots = {R::T, (fault & Fault::BlendEdges) ? R::Edges : R::Weights}, .inputs = 2,
                          .descriptor_slot = {slotOf(2, 0), slotOf(2, 1)}, .vs_block = Block::SmaaMetrics, .ps_block = Block::SmaaMetrics,
                          .blend = {0xe0, StateBase::Smaa}, .depth_stencil = {0xe8, StateBase::Smaa}, .samplers = 0x4, .viewport = 1};
    t.steps[StepPost2] = {.step = StepPost2, .kind = Kind::Dispatch, .ps = t.post2.command.program, .target = R::T, .target_format = SceneFormat,
                          .view_format = SceneFormat, .ps_block = Block::Post};
    t.steps[StepOverlays] = {.step = StepOverlays, .kind = Kind::GameDraws, .target = plan.overlays ? R::T : R::None};
    // HdrOutput writes raster at ctx + 0x46c8, depth-stencil at ctx + 0x46e0.
    // Both shaders and depth-stencil come through the global device.
    t.steps[StepHdr] = {.step = StepHdr, .kind = Kind::Draw, .vs = plan.hdr.draw.vertex, .ps = plan.hdr.draw.fragment, .vs_field = {0x838, 0},
                        .ps_field = {0xff8, 0}, .target = R::Display, .target_format = DisplayStorageFormat, .view_format = DisplayViewFormat,
                        .slots = {(fault & Fault::HdrReadsS) ? R::S : R::T}, .inputs = 1, .descriptor_slot = {0}, .vs_block = Block::None,
                        .ps_block = Block::Hdr, .blend = {0x3ca8}, .raster = {0x3bf8}, .depth_stencil = {0x3c20, StateBase::GlobalDevice},
                        .samplers = 0x1, .viewport = 2};
    t.steps[StepPresenter] = {.step = StepPresenter, .kind = Kind::Handoff, .slots = {R::Display}, .inputs = 1};
    for (const auto& c : t.steps) {
        if (c.kind != Kind::Draw) continue;
        for (u32 i = 0; i < c.inputs; i++)
            if (c.descriptor_slot[i] >= c.inputs || c.slots[c.descriptor_slot[i]] == R::None) return why = "slot_without_input", std::nullopt;
    }
    return t;
}
/// The role a Post 2 slot stands for, in this stage's names
constexpr Role OfPost(Core::PostOwn::Role r) {
    using P = Core::PostOwn::Role;
    switch (r) {
    case P::Target: return Role::T;
    case P::Colour: return Role::S;
    case P::Bloom: return Role::Bloom;
    case P::Remap0: return Role::Remap0;
    case P::Remap1: return Role::Remap1;
    default: return Role::None;
    }
}
} // namespace display_stage
