// SPDX-License-Identifier: GPL-2.0-or-later
// frame_plan: the declared passes of a frame -> the order they are recorded in, the barriers between them by name, and what may run on a second compute queue.
// The order passes are declared in is what they mean: a read sees the last write declared before it.
//   Two uses that meet in memory, one of them a write, are ordered: by a barrier on one queue, by a wait across queues. Two reads never are.
//   Meeting is judged in memory: the same resource by its bytes, or mips and layers; two resources by the allocation they share.
//   A pass that does not say what it touches touches everything.
//   What earlier frames left on the queues is carried into the next plan (Carried): frames overlap on the device, and memory written in place, or a picture one frame leaves and the
//   next one builds on, is ordered like everything else.
// What this does NOT decide: when recorded work may be submitted (the game's submit does, issue 74), and how long storage lives (flights.h).
// Ideas taken from: Granite (a read already served needs no second barrier; order by dependency depth), AMD RPS (barriers of one level are one batch), Khronos (chains of barriers).
#pragma once
#include "render_core/graph.h"

namespace render {
/// Kinds of work: one bit per stage for reading, one for writing
using WorkMask = u32;
[[nodiscard]] constexpr WorkMask Work(Stage s, bool write) { return 1u << (2 * static_cast<u32>(s) + (write ? 1 : 0)); }
inline constexpr WorkMask AllWork = (1u << (2 * (static_cast<u32>(Stage::Copy) + 1))) - 1, AllWrites = AllWork & 0xaaaaaaaau;

/// What a use or a barrier covers: bytes of a buffer, or mips x layers of an image. The ends are behind the last one
struct Part {
    u64 begin{}, end{~0ull};
    u32 mip{}, mip_end{~0u}, layer{}, layer_end{~0u};
    bool operator==(const Part&) const = default;
    [[nodiscard]] bool Meets(const Part& o) const { return begin < o.end && o.begin < end && mip < o.mip_end && o.mip < mip_end && layer < o.layer_end && o.layer < layer_end; }
    [[nodiscard]] bool Holds(const Part& o) const { return begin <= o.begin && o.end <= end && mip <= o.mip && o.mip_end <= mip_end && layer <= o.layer && o.layer_end <= layer_end; }
};
struct PassUse {
    Key resource{};
    Stage stage{Stage::Compute};
    bool write{};
    Part part{};
    bool keeps{}; ///< a write that leaves some of it as it was (blending, a sparse or an indirect write): it needs what was there, and proves nothing about the rest
    WorkMask also{}; ///< a write that keeps: the same part is looked at by these other kinds of reading at the same time (a depth target whose stencil counts while its depth is sampled)
};
enum class Lane : u8 { Graphics, Compute };
struct PassDecl {
    std::string name;
    std::vector<PassUse> uses;
    bool beside{};  ///< allowed on the second queue (its own work is compute only)
    bool unknown{}; ///< it does not say what it touches
};
struct PlanRules {
    bool keep_order{true};   ///< one queue's passes stay in the order declared
    bool second_queue{false};
};
/// Earlier work of the kinds `from` before later work of the kinds `to`, for this part of this resource. No name: for all memory
struct PlannedBarrier {
    Key resource{};
    bool image{};
    Part part{};
    WorkMask from{}, to{};
};
/// A use that is on a queue already, as later frames have to see it
struct CarriedUse {
    Key resource{};
    bool image{}, write{}, keeps{}, everything{}; ///< keeps: as PassUse; everything: by a pass that did not say what it touches
    Part part{};
    WorkMask work{};
    u64 allocation{}, begin{}, end{}; ///< its memory: a resource that was given other storage since is not the same one any more
    Lane lane{Lane::Graphics};
    u64 frame{};                      ///< the newest frame that did it
    std::array<WorkMask, 2> shown{};  ///< a write: the kinds of work per queue that were already shown it
    u64 storage{};
};
/// What the frames up to now left behind, the oldest first. Only PlanFrame adds to it; the owner of the queues says what is finished
struct Carried {
    static constexpr std::size_t Most = 4096; ///< more than this become one use of everything: one wait too many, never one too few
    std::vector<CarriedUse> uses;
    /// The device finished frame `frame` on this queue. Nobody has to wait for a read of it any more. A write stays: that it is done does not show it to anybody
    /// One more use, behind all the others. What a write of all of it stands in front of for everybody is forgotten
    void Add(const CarriedUse& u);
    void Finished(Lane lane, u64 frame) { std::erase_if(uses, [&](const CarriedUse& u) { return !u.write && !u.everything && u.lane == lane && u.frame <= frame; }); }
};
struct PlanStep {
    u32 pass{}; ///< its number in the list, from 0 on
    Lane lane{Lane::Graphics};
    u32 level{};
    std::vector<PlannedBarrier> before{}; ///< one batch, recorded in front of it
    std::vector<u32> waits{};             ///< steps of the other queue that must be finished (at most one: later ones cover earlier ones)
    bool signals{};                     ///< a step of the other queue waits for it: its queue's work is cut behind it
    u64 waits_frame{};                  ///< an earlier frame that must be finished on the other queue first, all of it (0: none)
};
struct FramePlan {
    std::vector<PlanStep> steps;  ///< as recorded; each queue runs its own in this order
    std::vector<Node> needs;      ///< per pass (number + 1): the passes it directly depends on
    std::vector<Key> on_both;     ///< resources both queues touch: their memory must be made for both, or the plan is not used
    u32 levels{}, barriers{}, cuts{};
    std::vector<std::vector<CarriedUse>> uses; ///< per pass, with its queue
    Carried after; ///< for the next frame's plan, once this one is on the queues, all of it
};
/// What a read finds must be there, all of it: written in this frame by declared writes (together, mip by mip, layer by layer, through other buffers of the same memory too), or
/// the resource's own published contents for what they left. An undeclared pass proves nothing. Memory written through an image, or under one, is lost for the other name.
/// A resource that is not ready yet (ResourceState::ready) holds nothing a pass may build on but what this frame's passes declare to write into it. Its writer is a pass by number + 1:
/// that pass must be in the list and declare the write (an undeclared one does not count), and a read it has to serve comes after it. A writer outside the list (0) is nothing the plan
/// can order: whoever touches that memory, under this name or another, or does not say what it touches, is refused.
/// Refused: a read not covered like that, an unknown resource, one without storage, a pass that writes a part it also names otherwise (what one use can say, PassUse::also, is one use)
/// `before`: what earlier frames left (the `after` of the last plan that was submitted: a plan that was not changes nothing). It orders, it fills nothing: contents from before the frame
/// are what the table says is published
[[nodiscard]] Result<FramePlan> PlanFrame(std::span<const PassDecl> passes, const ResourceTable& frame, const PlanRules& rules = {}, const Carried& before = {});
/// The same when only the first `steps` steps went out and the rest was given up. (`after` would be wrong then: a write that never ran must not hide the ones before it.)
[[nodiscard]] Carried Left(const FramePlan& plan, const Carried& before, std::size_t steps);
} // namespace render
