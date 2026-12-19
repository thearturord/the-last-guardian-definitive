// SPDX-License-Identifier: GPL-2.0-or-later
// Depth of field, Post 1 and Post 2 as commands over named resources: which program, how many groups, which resource in which of the game's
// slots, which constant block and samplers, on which of the game's contexts. Pure: no engine, no device. Header only for now: the offline replay
// (tests/m4/post_own/post_stage.cpp) takes its commands from here, so what it proves is this table. A live path would take the same table (as
// native/fog_live/stage.h is shared by the fog's live path and its replay); that path is not written.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include "post_live/plan.h"

namespace Core::PostOwn {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
/// What a slot holds
enum class Role : u8 { None, Lit, Depth, Motion, Fog, DofY, DofX, Target, Colour, Bloom, Remap0, Remap1, OtherDepth };
/// Faults of the table, for the deliberate failures of the replay
namespace Fault {
enum : u32 {
    ShortPost1 = 1, ///< Post 1's groups in y halved: the lower part of T is not written
    SkipDofY = 2,   ///< depth of field x reads the lit colour instead of y's output (a broken link of the chain)
    OtherDepth = 4, ///< all three async programs read the other depth texture of the pair (the interval before's)
    ShortPost2 = 8, ///< Post 2's groups in y halved
};
}
enum : u32 { DofYStep, DofXStep, Post1Step, Post2Step, Commands };
inline constexpr std::array<const char*, Commands> Names{"depth of field y", "depth of field x", "post 1", "post 2"};
inline constexpr std::array<u32, Commands> Programs{0x0cb316f0u, 0x0d3c17fdu, 0x1ebf41f2u, 0xcc9d059fu};
enum class Context : u8 { Async, Graphics };
/// Samplers by the game's slot (bits): s0 point clamp, s2 linear clamp
namespace Sampler {
enum : u32 { PointClamp = 1u << 0, LinearClamp = 1u << 2 };
}
struct Command {
    u32 step{};
    u32 program{};
    std::array<u32, 3> groups{};
    std::array<Role, 8> srvs{}; ///< t0..t7 (a slot the program does not read: None)
    Role uav{};                 ///< u0
    u32 block_slot{7};          ///< cb7 ConstantBufferPostProcess, 608 bytes, the context's own range
    u32 samplers{};             ///< Sampler bits
    Context context{};
};
struct AsyncStage {
    frame_passes::PostAsyncPlan plan;
    std::array<Command, 3> commands;
};
struct FinishStage {
    frame_passes::PostFinishPlan plan;
    Command command;
};
/// The async half's commands for the interval, or why not (a static text). `fault` (Fault) makes the table wrong on purpose, after planning.
inline std::optional<AsyncStage> AsyncStageFor(const frame_passes::PostFacts& f, const char*& why, u32 fault = 0) {
    auto plan = frame_passes::PlanPostAsync(f, why);
    if (!plan) return {};
    AsyncStage s{.plan = *plan};
    const auto& w = plan->compute;
    using R = Role;
    const R depth = (fault & Fault::OtherDepth) != 0 ? R::OtherDepth : R::Depth;
    if ((fault & Fault::OtherDepth) != 0 && f.otherDepth == 0) return why = "fault_without_other_depth", std::nullopt;
    s.commands[DofYStep] = {.step = DofYStep, .program = Programs[DofYStep], .groups = w[0].groups, .srvs = {R::Lit, depth}, .uav = R::DofY,
                            .context = Context::Async};
    s.commands[DofXStep] = {.step = DofXStep, .program = Programs[DofXStep], .groups = w[1].groups,
                            .srvs = {(fault & Fault::SkipDofY) != 0 ? R::Lit : R::DofY, depth}, .uav = R::DofX, .context = Context::Async};
    s.commands[Post1Step] = {.step = Post1Step, .program = Programs[Post1Step], .groups = w[2].groups,
                             .srvs = {R::DofX, depth, R::None, R::None, R::Motion, R::Fog}, .uav = R::Target,
                             .samplers = Sampler::PointClamp | Sampler::LinearClamp, .context = Context::Async};
    if ((fault & Fault::ShortPost1) != 0) s.commands[Post1Step].groups[1] /= 2;
    return s;
}
/// Post 2's command for the interval, or why not.
inline std::optional<FinishStage> FinishStageFor(const frame_passes::FinishFacts& f, const char*& why, u32 fault = 0) {
    auto plan = frame_passes::PlanPostFinish(f, why);
    if (!plan) return {};
    using R = Role;
    FinishStage s{.plan = *plan};
    s.command = {.step = Post2Step, .program = Programs[Post2Step], .groups = plan->compute.groups,
                 .srvs = {R::Colour, R::None, R::None, R::Bloom, R::None, R::None, R::Remap0, R::Remap1}, .uav = R::Target,
                 .samplers = Sampler::LinearClamp, .context = Context::Graphics};
    if ((fault & Fault::ShortPost2) != 0) s.command.groups[1] /= 2;
    return s;
}
/// The storage a role stands for in the interval's facts (0: none)
inline u64 StorageOf(const frame_passes::PostFacts* a, const frame_passes::FinishFacts* b, Role role) {
    switch (role) {
    case Role::Lit: return a ? a->lit.storage : 0;
    case Role::Depth: return a ? a->depth.storage : 0;
    case Role::OtherDepth: return a ? a->otherDepth : 0;
    case Role::Motion: return a ? a->motion.storage : 0;
    case Role::Fog: return a ? a->fog.storage : 0;
    case Role::DofY: return a ? a->dofY.storage : 0;
    case Role::DofX: return a ? a->dofX.storage : 0;
    case Role::Target: return a ? a->target.storage : b ? b->target.storage : 0;
    case Role::Colour: return b ? b->colour.storage : 0;
    case Role::Bloom: return b ? b->bloom.storage : 0;
    case Role::Remap0: return b ? b->remap0.storage : 0;
    case Role::Remap1: return b ? b->remap1.storage : 0;
    default: return 0;
    }
}
/// Whether the program reads SRV `slot` (the game's reflection)
constexpr bool Reads(u32 program, u32 slot) {
    switch (program) {
    case 0x0cb316f0u: case 0x0d3c17fdu: return slot <= 1;
    case 0x1ebf41f2u: return slot <= 1 || slot == 4 || slot == 5;
    case 0xcc9d059fu: return slot == 0 || slot == 3 || slot == 6 || slot == 7;
    default: return false;
    }
}
/// The game's slot of each image a recorded dispatch binds, in the recorded order (the recompiled programs' binding order; checked against the
/// reflection by format and size in the replay): t n, or 100 for u0
constexpr u32 SlotOf(u32 program, u32 image) {
    switch (program) {
    case 0x0cb316f0u: case 0x0d3c17fdu: return image == 0 ? 0 : image == 1 ? 1 : image == 2 ? 100 : ~0u;
    case 0x1ebf41f2u: return image == 0 ? 100 : image == 1 ? 0 : image == 2 ? 4 : image == 3 ? 1 : image == 4 ? 5 : ~0u;
    case 0xcc9d059fu: return image == 0 ? 100 : image == 1 ? 0 : image == 2 ? 3 : image == 3 ? 6 : image == 4 ? 7 : ~0u;
    default: return ~0u;
    }
}
} // namespace Core::PostOwn
