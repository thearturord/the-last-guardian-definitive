// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-driven shadows G1 / G2 (documents/native plan/gpu-driven-shadows.md), 2026-12-12. Off unless TLG_VKB_GPU_SHADOWS=1 (2: with the verify mode).
//
// A batch of record-mode draws of a depth-only pass is drawn as one vkCmdDrawIndexedIndirect per group (pipeline, dynamic state, push data, index buffer) instead of
// one command sequence per draw. The draw's row base (its slots in the global table) rides in the indirect command's firstInstance; the record-mode shaders of the
// group's twin pipeline read it from gl_BaseInstance (G1, profile row_base_from_draw). The plan is made where the batch is flushed (the capture thread); the
// recording thread binds once per group. Kept generic over the draw entry so the G-buffer can use it later (Track R): the caller says which draws may join.
//
// Verify (=2): for a sampled batch the recording thread draws the old per-draw path into twin depth target A and the indirect path into twin B (both cleared alike),
// copies both to host memory, and a checker thread compares them once the GPU is done (/gpu_shadows: texels compared, texels that differ, passes checked).
#pragma once

#include <span>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

#include "common/types.h"

namespace VkbVulkan {
class Instance;
struct FixedState;
} // namespace VkbVulkan

namespace Core::Vkb::Indirect {

/// TLG_VKB_GPU_SHADOWS: 0 off, 1 on, 2 on with the verify mode
[[nodiscard]] u32 Mode();
[[nodiscard]] inline bool On() {
    return Mode() != 0;
}
/// The batch size for depth-only shadow passes while on (TLG_VKB_GPU_SHADOWS_BATCH, default 1024; the plain cut is 128)
[[nodiscard]] u32 ShadowBatchMax();
/// The draw's result does not depend on its order among the others of a depth-only pass: no stencil test, no depth bounds test, a monotonic depth compare
[[nodiscard]] bool OrderSafe(const VkbVulkan::FixedState& fixed);

/// One draw as the planner sees it
struct Entry {
    u64 key{};       ///< what must be equal inside a group (pipeline, state, push data but the row base, index buffer and type)
    bool join{};     ///< may join a group (else drawn alone, in the old way)
    u32 index_count{}, instance_count{1}, first_index{}; ///< first_index: in elements from the start of the index buffer
    s32 vertex_offset{};
    u32 row_base{};
};
struct Group {
    u32 rep{};   ///< the index of its first draw (its pipeline, state and push data stand for the group)
    u32 count{}; ///< indirect commands
    u64 args_offset{};
};
struct Plan {
    bool valid{};
    vk::Buffer args{};
    std::vector<Group> groups;
    std::vector<u32> alone; ///< draws drawn one by one, after the groups
};
/// Groups the entries (stable: draw order inside a group) and writes the indirect commands into `args` (mapped, 20 bytes each, `n` of them at most)
void BuildPlan(std::span<const Entry> entries, vk::Buffer args, u64 args_offset, void* args_data, Plan& out);

void Init(const VkbVulkan::Instance& instance);
/// Verify: true when this batch is checked (the checker is free); then the caller draws via BeginTwin / EndTwin twice (A old, B new) and calls Finish
[[nodiscard]] bool VerifyThis();
/// Begins dynamic rendering into twin `which` (0 A, 1 B) of the given format, size and layers, cleared to `clear_depth` (after a full barrier)
bool BeginTwin(vk::CommandBuffer cmd, u32 which, vk::Format format, bool has_stencil, vk::Extent2D extent, u32 layers, float clear_depth);
void EndTwin(vk::CommandBuffer cmd);
/// Copies both twins to host memory and hands them to the checker for timeline value `value`
void FinishVerify(vk::CommandBuffer cmd, u64 value, u32 draws, u32 groups);
/// The checked batch could not be drawn into the twins: the checker is free again
void AbortVerify();

void NoteBatch(u32 draws, u32 groups, u32 alone, bool refused_order);
nlohmann::json Report();

} // namespace Core::Vkb::Indirect
