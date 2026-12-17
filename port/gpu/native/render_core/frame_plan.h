// SPDX-License-Identifier: GPL-2.0-or-later
// frame_plan: the declared passes of a frame -> the order they are recorded in, the barriers between them by name, and what may run on a second compute queue.
// The order passes are declared in is what they mean: a read sees the last write declared before it.
//   Two uses that meet in memory, one of them a write, are ordered: by a barrier on one queue, by a wait across queues. Two reads never are.
//   Meeting is judged in memory: the same resource by its bytes, or mips and layers; two resources by the allocation they share.
//   A pass that does not say what it touches touches everything.
// What this does NOT decide: when recorded work may be submitted (the game's submit does, issue 74), and what the frame before left behind (the recorder's own tracker does).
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
struct PlanStep {
    u32 pass{}; ///< its number in the list, from 0 on
    Lane lane{Lane::Graphics};
    u32 level{};
    std::vector<PlannedBarrier> before{}; ///< one batch, recorded in front of it
    std::vector<u32> waits{};             ///< steps of the other queue that must be finished (at most one: later ones cover earlier ones)
    bool signals{};                     ///< a step of the other queue waits for it: its queue's work is cut behind it
};
struct FramePlan {
    std::vector<PlanStep> steps;  ///< as recorded; each queue runs its own in this order
    std::vector<Node> needs;      ///< per pass (number + 1): the passes it directly depends on
    std::vector<Key> on_both;     ///< resources both queues touch: their memory must be made for both, or the plan is not used
    u32 levels{}, barriers{}, cuts{};
};
/// What a read finds must be there, all of it: written in this frame by declared writes (together, mip by mip, layer by layer, through other buffers of the same memory too), or
/// the resource's own published contents for what they left. An undeclared pass proves nothing. Memory written through an image, or under one, is lost for the other name.
/// A resource that is not ready yet (ResourceState::ready) holds nothing a pass may build on but what this frame's passes declare to write into it. Its writer is a pass by number + 1:
/// that pass must be in the list and declare the write (an undeclared one does not count), and a read it has to serve comes after it. A writer outside the list (0) is nothing the plan
/// can order: whoever touches that memory, under this name or another, or does not say what it touches, is refused.
/// Refused: a read not covered like that, an unknown resource, one without storage, a pass that writes a part it also names otherwise
[[nodiscard]] Result<FramePlan> PlanFrame(std::span<const PassDecl> passes, const ResourceTable& frame, const PlanRules& rules = {});
} // namespace render
