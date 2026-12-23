// SPDX-License-Identifier: GPL-2.0-or-later
// exp-shadow-scene: what every piece of the graphics queue's work costs the GPU. Test only, inert until armed (/gpu_costs?level=1|2; ?level=0 ends it; ?dump=1&name=x).
// A timestamp is written once everything in front of it is done, so the time between two neighbours in a command buffer is what the work between them added. Every
// timestamp of an armed command buffer gets a label: which job, pass and program, or which part of a native pass. Nothing is left over: what has no label is a row too.
//   level 1  behind every job, pass, dispatch and part of a native pass
//   level 2  also behind every draw
// The job ids are those of /coord_trace (armed beside it), which has the dependencies.
#pragma once
#include <atomic>
#include <span>
#include "common/types.h"

namespace Core::Vkb::GpuCosts {
enum What : u8 {
    Between = 0, ///< nothing said what it was: barriers, state, the start of a pass
    Dispatch,    ///< a: program, b: groups x | y << 20 | z << 40 (0: indirect), count: the engine's shader number
    Draw,        ///< a: the mesh (hash of its index range), b: program, count: indices
    Pass,        ///< the end of a render pass: what its last draws had left to do
    Native,      ///< a: part (below), b: what it draws with, count: indices
    Job,         ///< the rest of a job
    Submit,
};
enum Part : u64 { PartBefore = 1, ShadowCopy, ShadowStill, ShadowDraws, ShadowTimer, GeometryDepth, GeometryColour, GeometryTimer };
constexpr u64 OfLight(u64 part, u64 light) { return part | light << 8; } ///< a shadow part of another light view than the first
struct Label {
    u64 a{}, b{}, target{};   ///< target: the pass's depth image, or its first colour image without one
    u32 job{}, count{}, pass{~0u};
    u16 width{}, height{};
    u8 what{}, work{}, colours{};
};
struct Row {
    u64 value, begin, end;    ///< submission; steady ns
    u64 a, b, target;
    u32 job, count, pass, index;
    u16 width, height;
    u8 what, work, colours, level;
    u64 native;               ///< 0
};
static_assert(sizeof(Row) == 80);
extern std::atomic<u32> g_level;
[[nodiscard]] inline u32 Level() { return g_level.load(std::memory_order_relaxed); }
/// The GPU has finished a command buffer: its timestamps (steady ns) and their labels. A label says what ran up to its timestamp
void Done(u64 value, u32 level, std::span<const u64> ns, std::span<const Label> labels);
void Register(); ///< the endpoint, at the first flip
[[nodiscard]] u64 JobName(const char* type); ///< label a of a job: its type, which names the function that made it (the dump's "jobs" says which)
void NoteFull(); ///< a command buffer had no room for another timestamp
/// The bytes a dispatch reads, small ones the CPU can see: hashed (0: not readable here). The trace gets them (CoordTrace::Input)
void NoteInput(u32 index, const u8* bytes, u64 size);
} // namespace Core::Vkb::GpuCosts
